/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 直播fmp4分片时间空洞回归用例
// 覆盖: 就绪前缓存的音频早于首个关键帧时，音视频同步会让视频时间戳跳变，时长不足以覆盖到下一帧的帧应等下一帧一起输出，否则mse播放器没有画面；
//       等待的帧内容、时间戳和关键帧标记不变；标记为关键帧的切片，其首个画面应为关键帧；不需要等待时不应推迟输出；录制为文件时不应丢失最后一帧。
// Regression test for the time gap between the segments of live fmp4: if the audio cached before the tracks are ready is earlier than the first
// key frame, the audio and video synchronization makes the video timestamp jump, and the frame whose duration is too short to reach the next one
// should be output together with the next one, otherwise mse players show no picture. The content, the timestamp and the key frame flag of the
// waiting frame should not change, the first picture of a segment marked as a key frame should be a key frame, the output should not be delayed
// if there is no need to wait, and the last frame should not be lost when recording to a file.

#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "Extension/Factory.h"
#include "Record/MP4Demuxer.h"
#include "Record/MP4Muxer.h"
#include "Util/File.h"
#include "ext-codec/AAC.h"
#include "ext-codec/H264.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

#ifdef ENABLE_MP4
namespace {

// track的index，不从0开始以便区分
// The index of the tracks, which does not start from 0 to distinguish them
constexpr int kVideo = 10;
constexpr int kAudio = 11;
constexpr int kAudio2 = 12;
constexpr int kVideo2 = 13;

struct Sample {
    int64_t dts;
    int64_t pts;
    int64_t duration;
    bool key;
    string data;
    // 所在切片的时间戳
    // The timestamp of its segment
    int64_t stamp;
};

uint32_t readU32(const string &data, size_t pos) {
    if (pos + 4 > data.size()) {
        throw runtime_error("truncated fmp4 box");
    }
    auto ptr = (const uint8_t *)data.data() + pos;
    return ((uint32_t)ptr[0] << 24) | (ptr[1] << 16) | (ptr[2] << 8) | ptr[3];
}

void check(bool ok, const string &what) {
    if (!ok) {
        throw runtime_error(what);
    }
}

// 只解析需要的字段；track_ID从1开始，与添加顺序一致，依次为首路视频、两路音频
// Only the needed fields are parsed. The track_ID starts from 1 in the order of addition, they are the first video and the two audios
class LiveMuxer : public MP4MuxerMemory {
public:
    vector<Sample> video;
    vector<Sample> audio;
    vector<Sample> audio2;
    int audio_segments = 0;

    void addTrackCompleted() override { getInitSegment(); }

private:
    void onSegmentData(string data, uint64_t stamp, bool key) override {
        check(!data.empty(), "empty segment");
        if (!haveVideo()) {
            // 纯音频时，每个切片都应标记
            // Each segment should be marked if there is only audio
            check(key, "an audio segment is not marked");
            ++audio_segments;
            return;
        }
        auto count = video.size();
        parse(data, 0, data.size());
        // 标记之后的第一个画面应为关键帧，标记之前不应有关键帧
        // The first picture after the mark should be a key frame, and there should be no key frame before the mark
        _key |= key;
        for (; count < video.size(); ++count) {
            video[count].stamp = stamp;
            check(video[count].key == _key, "video frame " + to_string(count) + " does not match the mark of the segment");
            _key = false;
        }
    }

    void parse(const string &data, size_t pos, size_t end) {
        while (pos + 8 <= end) {
            size_t size = readU32(data, pos);
            auto type = data.substr(pos + 4, 4);
            if (size < 8 || pos + size > end) {
                throw runtime_error("bad fmp4 box: " + type);
            }
            auto body = pos + 8;
            if (type == "moof") {
                _moof = pos;
                parse(data, body, pos + size);
            } else if (type == "traf") {
                parse(data, body, pos + size);
            } else if (type == "tfhd") {
                auto flags = readU32(data, body) & 0xFFFFFF;
                _track_id = readU32(data, body + 4);
                // base-data-offset、sample-description-index之后是默认时长和默认大小
                // The default duration and size are after the base-data-offset and the sample-description-index
                auto offset = body + 8 + (flags & 0x01 ? 8 : 0) + (flags & 0x02 ? 4 : 0);
                _duration = flags & 0x08 ? readU32(data, offset) : 0;
                _size = flags & 0x10 ? readU32(data, offset + (flags & 0x08 ? 4 : 0)) : 0;
            } else if (type == "tfdt") {
                _dts = readU32(data, body + (data[body] ? 8 : 4));
            } else if (type == "trun") {
                onTrun(data, body);
            }
            pos += size;
        }
    }

    void onTrun(const string &data, size_t pos) {
        auto flags = readU32(data, pos) & 0xFFFFFF;
        auto count = readU32(data, pos + 4);
        // data-offset相对于moof；只有首帧有标记时才是关键帧
        // The data-offset is relative to the moof. Only the first frame can be a key frame, which has the first-sample-flags
        auto data_pos = _moof + readU32(data, pos + 8);
        bool key = (flags & 0x04) != 0;
        pos += 12 + (key ? 4 : 0);
        while (count--) {
            auto read = [&](uint32_t flag, uint32_t def) {
                auto ret = flags & flag ? readU32(data, pos) : def;
                pos += flags & flag ? 4 : 0;
                return ret;
            };
            int64_t duration = read(0x100, _duration);
            auto size = read(0x200, _size);
            auto cts = (int32_t)read(0x800, 0);
            (_track_id == 1 ? video : _track_id == 2 ? audio : audio2).emplace_back(Sample { _dts, _dts + cts, duration, key, data.substr(data_pos, size), 0 });
            _dts += duration;
            data_pos += size;
            key = false;
        }
    }

private:
    bool _key = false;
    size_t _moof = 0;
    uint32_t _track_id = 0;
    uint32_t _duration = 0;
    uint32_t _size = 0;
    int64_t _dts = 0;
};

// h264和vp8分别走合并和不合并两个分支
// The h264 frames are merged and the vp8 frames are not
string videoData(CodecId codec, int index, bool key) {
    if (codec == CodecVP8) {
        return key ? string("\x10\x00\x00\x9D\x01\x2A\x40\x01\xF0\x00", 10) + (char)index : string("\x11\x00\x00", 3) + (char)index;
    }
    return string(key ? "\x65\x88" : "\x41\x9A", 2) + (char)index;
}

const string kAudioData("\x21\x10\x04\x60", 4);

// 视频帧按输入顺序编号，以便检查输出的内容
// The video frames are numbered in the input order to check the output
class Input {
public:
    Input(MediaSinkInterface &muxer, CodecId codec = CodecH264, const vector<int> &tracks = { kVideo, kAudio, kAudio2 }) : _muxer(muxer), _codec(codec) {
        for (auto index : tracks) {
            Track::Ptr track;
            if (index == kAudio || index == kAudio2) {
                track = std::make_shared<AACTrack>(string("\x12\x10", 2));
            } else if (codec == CodecH264) {
                track = std::make_shared<H264Track>(kSps, kPps, 0, 0);
            } else {
                track = Factory::getTrackByCodecId(codec);
                track->inputFrame(makeFrame(codec, videoData(codec, 0, true), 0, 0));
            }
            track->setIndex(index);
            muxer.addTrack(track);
        }
        muxer.addTrackCompleted();
    }

    void video(int64_t dts, bool key, int64_t cts = 0, int index = kVideo) {
        if (key && _codec == CodecH264) {
            input(index, CodecH264, "\x00\x00\x00\x01" + kSps, dts, dts + cts);
            input(index, CodecH264, "\x00\x00\x00\x01" + kPps, dts, dts + cts);
        }
        auto prefix = _codec == CodecH264 ? string("\x00\x00\x00\x01", 4) : string();
        input(index, _codec, prefix + videoData(_codec, video_count, key), dts, dts + cts);
        video_count += index == kVideo;
    }

    void audio(int64_t dts, int index = kAudio) {
        // 带adts头的aac
        // The aac with an adts header
        input(index, CodecAAC, string("\xFF\xF1\x50\x80\x01\x7F\xFC", 7) + kAudioData, dts, dts);
        audio_count += index == kAudio;
    }

    // 首个关键帧之后，先输出缓存的更早的音频，与MediaSink就绪时逐个track输出缓存一致
    // The earlier audio in the cache is output after the first key frame, the same as MediaSink which outputs the cache track by track once ready
    void lateVideo(int64_t dts, int64_t late, int64_t cts = 0) {
        video(dts, true, cts);
        for (auto stamp = dts - late; stamp < dts; stamp += 20) {
            audio(stamp);
        }
    }

    int video_count = 0;
    int audio_count = 0;

private:
    static Frame::Ptr makeFrame(CodecId codec, string data, int64_t dts, int64_t pts) {
        return Factory::getFrameFromBuffer(codec, std::make_shared<BufferString>(std::move(data)), dts, pts);
    }

    void input(int index, CodecId codec, string data, int64_t dts, int64_t pts) {
        auto frame = makeFrame(codec, std::move(data), dts, pts);
        frame->setIndex(index);
        _muxer.inputFrame(frame);
    }

private:
    const string kSps = string("\x67\x42\xC0\x1F\xDA\x01\x40\x16\xE8\x40\x00\x00\x03\x00\x40\x00\x00\x0F\x23\xC6\x0C\xA8", 22);
    const string kPps = string("\x68\xCE\x3C\x80", 4);
    MediaSinkInterface &_muxer;
    CodecId _codec;
};

// 间隔超过上一帧时长的两倍时，chrome会丢弃画面直到下一个关键帧
// Chrome discards the pictures until the next key frame if the interval exceeds twice the duration of the previous frame
void checkNoGap(const vector<Sample> &samples, size_t begin = 0) {
    for (size_t i = begin + 1; i < samples.size(); ++i) {
        auto step = samples[i].dts - samples[i - 1].dts;
        check(step >= 0 && step <= samples[i - 1].duration * 2, "step " + to_string(step) + "ms, duration " + to_string(samples[i - 1].duration)
              + "ms before frame " + to_string(i));
    }
}

void checkVideo(const vector<Sample> &samples, CodecId codec, int gop, int64_t cts = 0) {
    for (size_t i = 0; i < samples.size(); ++i) {
        auto &sample = samples[i];
        auto name = "video frame " + to_string(i);
        auto key = i % gop == 0;
        auto data = videoData(codec, i, key);
        check(sample.key == key, name + ": bad key frame flag");
        check(sample.data.size() >= data.size() && sample.data.substr(sample.data.size() - data.size()) == data, name + ": bad content");
        check(sample.pts - sample.dts == cts, name + ": bad pts");
    }
}

// 首个关键帧较晚时，视频的时间戳会跳变
// The timestamp of the video jumps if the first key frame is late
void testLateVideo(CodecId codec) {
    LiveMuxer muxer;
    Input input(muxer, codec);
    input.lateVideo(1800, 800, 80);
    // h264的首帧在合并器中，写入时音频已在其前面，因此跳变在首帧之后；vp8的在第二帧之后
    // The first h264 frame is in the merger, the audio is already ahead of it when it is written, so the jump is after it. That of vp8 is after the
    // second frame
    int merging = codec == CodecH264 ? 1 : 0;
    int jump = 1 - merging;
    check((int)muxer.video.size() == jump, "video frames: " + to_string(muxer.video.size()));
    for (int i = 1; i < 30; ++i) {
        input.video(1800 + i * 40, i % 10 == 0, 80);
        input.audio(1800 + i * 40);
        input.audio(1820 + i * 40);
        // 只有跳变前的一帧等待，视频等待时音频照常输出；音频的最后一帧在下次输入时输出
        // Only the frame before the jump waits, and the audio is output as usual while the video waits. The last audio frame is output at the next input
        check((int)muxer.video.size() == i + 1 - merging - (i == 1 ? 1 : 0), to_string(i + 1) + " frames input, " + to_string(muxer.video.size()) + " output");
        check((int)muxer.audio.size() == input.audio_count - 1, "the audio is delayed");
    }
    check(muxer.video[jump + 1].dts - muxer.video[jump].dts > 300, "the video timestamp does not jump");
    checkNoGap(muxer.video, jump);
    checkVideo(muxer.video, codec, 10, 80);
}

// 输入的时间戳已经同步过一次(间隔依次为557、345、40毫秒)，再次同步后，视频时间戳只增加1毫秒，然后恢复正常
// The input timestamp has been synchronized once (the intervals are 557, 345 and 40ms). After it is synchronized again, the timestamp of the video
// increases by only 1ms, and then it is normal
void testShortFrame() {
    LiveMuxer muxer;
    Input input(muxer);
    input.video(0, true);
    // 时间戳为0时视为尚未初始化，因此音频的相对时间戳少一个间隔
    // The timestamp 0 is regarded as uninitialized, so the relative timestamp of the audio is less by one interval
    for (int64_t dts = 0; dts < 577; dts += 20) {
        input.audio(dts);
    }
    input.audio(577);
    input.video(557, false);
    for (int64_t dts = 902; dts < 2000; dts += 40) {
        input.video(dts, false);
        input.audio(dts);
    }
    const int64_t expected[] = { 0, 557, 558, 598 };
    for (int i = 0; i < 4; ++i) {
        check(muxer.video[i].dts == expected[i], "video frame " + to_string(i) + ": " + to_string(muxer.video[i].dts) + "ms");
    }
    checkNoGap(muxer.video);
    checkVideo(muxer.video, CodecH264, 1000);
}

// 第二帧自己也需要等待时，仍应和首帧一起输出，否则首帧之后仍有空洞
// The second frame should still be output together with the first one even if it needs to wait too, otherwise there is still a gap after the first one
void testTwoJumps() {
    LiveMuxer muxer;
    Input input(muxer);
    input.lateVideo(1800, 340);
    input.video(2200, false);
    for (int64_t dts = 1800; dts < 3000; dts += 20) {
        input.audio(dts);
    }
    input.video(2240, false);
    input.audio(3000);
    check(muxer.video.size() == 2, "video frames: " + to_string(muxer.video.size()));
    checkNoGap(muxer.video);
}

// 有一帧较晚时，间隔不超过300毫秒的视频在其上一帧之后的跳变大于一帧小于两帧，间隔超过300毫秒的大于两帧小于三帧
// If a frame is late, the jump after its previous frame is between one frame and two frames for the video whose interval does not exceed 300ms, and it is
// between two frames and three frames for the video whose interval exceeds 300ms
void testLateFrame(int interval, int late) {
    LiveMuxer muxer;
    Input input(muxer);
    int64_t dts = 1000;
    for (int i = 0; i < 20; ++i) {
        input.video(dts, i == 0);
        auto next = dts + (i == 9 ? late : interval);
        for (; dts < next; dts += 10) {
            input.audio(dts);
        }
    }
    check(muxer.video[10].dts - muxer.video[9].dts > 500, "the video timestamp does not jump");
    checkNoGap(muxer.video, 1);
    checkVideo(muxer.video, CodecH264, 1000);
}

// 间隔超过300毫秒时，视频每帧都会重新同步，时间戳每帧都会跳，但是不会有空洞，因此只有首帧需要等待
// If the interval exceeds 300ms, the video is synchronized again at each frame, so the timestamp jumps at each frame. However, there is no gap, so
// only the first frame needs to wait
void testLowFrameRate(int interval) {
    LiveMuxer muxer;
    Input input(muxer);
    input.lateVideo(1000, 0);
    int64_t audio = 1000;
    for (int i = 1; i < 20; ++i) {
        // 音频的到达有抖动
        // The arrival of the audio has jitter
        for (; audio < 1000 + i * interval + (i % 2 ? 40 : 0); audio += 20) {
            input.audio(audio);
        }
        input.video(1000 + i * interval, i % 5 == 0);
        input.audio(audio);
        audio += 20;
        check((int)muxer.video.size() == (i == 1 ? 0 : i), to_string(i + 1) + " frames input, " + to_string(muxer.video.size()) + " output");
    }
    checkNoGap(muxer.video);
    checkVideo(muxer.video, CodecH264, 5);
}

// 关键帧的上一帧或关键帧自己需要等待时，关键帧的标记不能提前；LiveMuxer会检查标记
// If the frame before the key frame or the key frame itself needs to wait, the key frame should not be marked in advance. The mark is checked by LiveMuxer
void testKeyFrame(CodecId codec, bool key_wait) {
    LiveMuxer muxer;
    Input input(muxer, codec);
    vector<int64_t> stamps;
    int64_t dts = 1000;
    for (int i = 0; i < 50; ++i) {
        // 关键帧之前的两帧时间戳相同，因此第二帧需要等待；key_wait为真时关键帧的时间戳也相同
        // The timestamps of the two frames before the key frame are the same, so the second one needs to wait. The key frame has the same
        // timestamp too if key_wait is true
        dts += i % 10 == 9 || (key_wait && i % 10 == 0) ? 0 : 40;
        stamps.emplace_back(dts);
        input.video(dts, i % 10 == 0);
        input.audio(dts);
        input.audio(dts + 20);
    }
    check(muxer.video.size() >= 48, "video frames: " + to_string(muxer.video.size()));
    checkNoGap(muxer.video, 1);
    checkVideo(muxer.video, codec, 10);
    // 关键帧的上一帧单独输出，其切片的时间戳与不等待时一致，即h264为触发合并器输出它的下一帧，vp8为它自己
    // The frame before the key frame is output alone, and the timestamp of its segment is the same as that without waiting, which is the next frame
    // that makes the merger output it for h264, and itself for vp8
    for (size_t i = 9; i < muxer.video.size(); i += 10) {
        check(muxer.video[i].stamp == stamps[codec == CodecH264 ? i + 1 : i], "bad segment timestamp of video frame " + to_string(i));
    }
}

// 没有音频且间隔超过300毫秒时，时间戳每帧只增加1毫秒，每两帧就有一帧等待；全是关键帧时，每个切片都应标记，LiveMuxer会检查
// If there is no audio and the interval exceeds 300ms, the timestamp increases by only 1ms for each frame, so one of every two frames waits. If all the
// frames are key frames, each segment should be marked, which is checked by LiveMuxer
void testAllKeyFrames(CodecId codec) {
    LiveMuxer muxer;
    Input input(muxer, codec, { kVideo });
    for (int i = 0; i < 50; ++i) {
        input.video(1000 + i * 500, true);
    }
    check(muxer.video.size() >= 48, "video frames: " + to_string(muxer.video.size()));
    checkVideo(muxer.video, codec, 1);
}

// 另一路视频在等待时，不影响本路关键帧的标记，LiveMuxer会检查首路视频
// The mark of the key frames is not affected by the waiting of the other video track. The first video track is checked by LiveMuxer
void testTwoVideos(CodecId codec) {
    LiveMuxer muxer;
    Input input(muxer, codec, { kVideo, kVideo2 });
    for (int i = 0; i < 100; ++i) {
        if (i % 13 == 0) {
            input.video(1000 + i * 40, i == 0, 0, kVideo2);
        }
        input.video(1000 + i * 40, i % 10 == 0);
    }
    check(muxer.video.size() >= 98, "video frames: " + to_string(muxer.video.size()));
    checkVideo(muxer.video, codec, 10);
}

// 重置后，不能再使用重置之前的等待状态
// The waiting state before the reset should not be used after the reset
void testReset() {
    LiveMuxer muxer;
    {
        // 重置时，关键帧在合并器中，其上一帧仍在等待
        // When it is reset, the key frame is in the merger and the frame before it is still waiting
        Input input(muxer);
        input.video(1000, true);
        input.video(1040, false);
        input.video(1040, false);
        input.video(1080, true);
        check(muxer.video.size() == 2, "video frames before the reset: " + to_string(muxer.video.size()));
    }
    muxer.resetTracks();
    muxer.video.clear();
    Input input(muxer);
    for (int i = 0; i < 6; ++i) {
        input.video(1000 + i * 40, i == 0);
    }
    check(muxer.video.size() == 4, "video frames: " + to_string(muxer.video.size()));
}

void testNoWait() {
    LiveMuxer muxer;
    Input input(muxer);
    for (int i = 0; i < 25; ++i) {
        // 第12帧只比上一帧晚2毫秒，仍不等待
        // The 12th frame is only 2ms later than the previous one, and it does not wait either
        input.video(i == 12 ? 1442 : 1000 + i * 40, i == 0, 80);
        // rtp的一个包有多个aac时，它们的时间戳相同，此时音频不应等待
        // The timestamps of the aac frames in one rtp packet are the same, and the audio should not wait in this case
        check((int)muxer.audio.size() == input.audio_count, "no wait: the audio is delayed");
        input.audio(1000 + i * 40);
        input.audio(1000 + i * 40);
        // 只有合并器中的一帧尚未输出
        // Only the frame in the merger is not output yet
        check((int)muxer.video.size() == i, "no wait: " + to_string(i + 1) + " video frames input, " + to_string(muxer.video.size()) + " output");
    }
}

// 第二路音频较晚时，其时间戳在首帧之后跳变
// The timestamp of the second audio track jumps after its first frame if it is late
void testSecondAudio() {
    LiveMuxer muxer;
    Input input(muxer);
    for (int i = 0; i < 25; ++i) {
        input.video(1000 + i * 40, i % 5 == 0);
        input.audio(1000 + i * 40);
        // 首帧等待第二帧时，有关键帧(第15帧)输入和输出
        // The key frame (the 15th one) is input and output when the first frame waits for the second one
        if (i == 14 || i > 16) {
            input.audio(1000 + i * 40, kAudio2);
        }
    }
    check(muxer.audio2.size() > 5, "audio frames: " + to_string(muxer.audio2.size()));
    check(muxer.audio2[1].dts - muxer.audio2[0].dts > 300, "the audio timestamp does not jump");
    checkNoGap(muxer.audio2);
    checkVideo(muxer.video, CodecH264, 5);
    for (auto &sample : muxer.audio2) {
        check(sample.data == kAudioData, "bad audio content");
    }
}

// 纯音频时，第二路音频等待不影响切片的标记，也不应输出空切片，LiveMuxer会检查
// If there is only audio, the waiting of the second audio track should not affect the mark of the segments, and no empty segment should be output, which
// are checked by LiveMuxer
void testAudioOnly() {
    LiveMuxer muxer;
    Input input(muxer, CodecH264, { kAudio, kAudio2 });
    for (int i = 0; i < 50; ++i) {
        input.audio(1000 + i * 20);
        if (i > 30) {
            input.audio(1000 + i * 20, kAudio2);
        }
    }
    // 第二路音频的首帧与第二帧一起输出，最后一帧尚未输出
    // The first frame of the second audio track is output together with the second one, and the last frame is not output yet
    check(muxer.audio_segments == 50 + 19 - 2, "audio only: " + to_string(muxer.audio_segments) + " segments");
}

void testRecord() {
    auto path = exeDir() + "test_fmp4_first_segment.mp4";
    {
        MP4Muxer muxer;
        muxer.openMP4(path);
        Input(muxer).lateVideo(1800, 800);
        muxer.flush();
        muxer.closeMP4();
    }
    size_t video_count = 0;
    {
        MP4Demuxer demuxer;
        demuxer.openMP4(path);
        bool key = false, eof = false;
        while (!eof) {
            auto frame = demuxer.readFrame(key, eof);
            video_count += frame && frame->getTrackType() == TrackVideo;
        }
    }
    File::delete_file(path);
    check(video_count == 1, "record: video frames in the file: " + to_string(video_count));
}

} // namespace
#endif // ENABLE_MP4

int main() {
    int ret = 0;
#ifdef ENABLE_MP4
    auto run = [&](const char *name, const function<void()> &test) {
        try {
            test();
        } catch (std::exception &ex) {
            cerr << "test_fmp4_first_segment failed, " << name << ": " << ex.what() << endl;
            ret = 1;
        }
    };
    for (auto codec : { CodecH264, CodecVP8 }) {
        run("late video", [&]() { testLateVideo(codec); });
        run("frame before the key frame", [&]() { testKeyFrame(codec, false); });
        run("waiting key frame", [&]() { testKeyFrame(codec, true); });
        run("all key frames", [&]() { testAllKeyFrames(codec); });
        run("two videos", [&]() { testTwoVideos(codec); });
    }
    run("short frame", testShortFrame);
    run("two jumps", testTwoJumps);
    for (auto interval : { 200, 250, 300 }) {
        run("late frame", [&]() { testLateFrame(interval, 360); });
    }
    run("late low frame rate frame", [&]() { testLateFrame(360, 900); });
    for (auto interval : { 360, 500 }) {
        run("low frame rate", [&]() { testLowFrameRate(interval); });
    }
    run("reset", testReset);
    run("no wait", testNoWait);
    run("second audio", testSecondAudio);
    run("audio only", testAudioOnly);
    run("record", testRecord);
#endif // ENABLE_MP4
    return ret;
}
