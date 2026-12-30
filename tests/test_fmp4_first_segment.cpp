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
// 覆盖: 就绪前缓存的音频早于首个关键帧时，音视频同步会让视频时间戳跳变，跳变前的一帧的时长应覆盖到下一帧，否则mse播放器没有画面；
//       没有跳变时不应推迟输出；录制为文件时不应丢失最后一帧。
// Regression test for the time gap between the segments of live fmp4: if the audio cached before the tracks are ready is earlier than the first
// key frame, the audio and video synchronization makes the video timestamp jump, and the duration of the frame before the jump should reach the
// next one, otherwise mse players show no picture. The output should not be delayed without a jump, and the last frame should not be lost
// when recording to a file.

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

constexpr int kVideo = 0;
constexpr int kAudio = 1;

struct Sample {
    int64_t dts;
    int64_t duration;
};

uint32_t readU32(const string &data, size_t pos) {
    if (pos + 4 > data.size()) {
        throw runtime_error("truncated fmp4 box");
    }
    auto ptr = (const uint8_t *)data.data() + pos;
    return ((uint32_t)ptr[0] << 24) | (ptr[1] << 16) | (ptr[2] << 8) | ptr[3];
}

// 每帧一个分片，只解析需要的字段；视频先添加，因此其track_ID为1
// Each frame is a segment, only the needed fields are parsed. The video is added first, so its track_ID is 1
class LiveMuxer : public MP4MuxerMemory {
public:
    vector<Sample> video;
    size_t audio_segments = 0;

    void addTrackCompleted() override { getInitSegment(); }

private:
    void onSegmentData(string data, uint64_t, bool) override {
        parse(data, 0, data.size());
    }

    void parse(const string &data, size_t pos, size_t end) {
        while (pos + 8 <= end) {
            size_t size = readU32(data, pos);
            auto type = data.substr(pos + 4, 4);
            if (size < 8 || pos + size > end) {
                throw runtime_error("bad fmp4 box: " + type);
            }
            auto body = pos + 8;
            if (type == "moof" || type == "traf") {
                parse(data, body, pos + size);
            } else if (type == "tfhd") {
                auto flags = readU32(data, body) & 0xFFFFFF;
                _track_id = readU32(data, body + 4);
                // base-data-offset、sample-description-index之后是默认时长
                // The default duration is after the base-data-offset and the sample-description-index
                auto offset = body + 8 + (flags & 0x01 ? 8 : 0) + (flags & 0x02 ? 4 : 0);
                _duration = flags & 0x08 ? readU32(data, offset) : 0;
            } else if (type == "tfdt") {
                _dts = readU32(data, body + (data[body] ? 8 : 4));
            } else if (type == "trun") {
                onTrun(data, body);
            }
            pos += size;
        }
    }

    void onTrun(const string &data, size_t pos) {
        if (_track_id != 1) {
            ++audio_segments;
            return;
        }
        auto flags = readU32(data, pos) & 0xFFFFFF;
        auto count = readU32(data, pos + 4);
        pos += 8 + (flags & 0x01 ? 4 : 0) + (flags & 0x04 ? 4 : 0);
        while (count--) {
            int64_t duration = flags & 0x100 ? readU32(data, pos) : _duration;
            video.emplace_back(Sample { _dts, duration });
            _dts += duration;
            for (auto flag : { 0x100, 0x200, 0x400, 0x800 }) {
                pos += flags & flag ? 4 : 0;
            }
        }
    }

private:
    uint32_t _track_id = 0;
    int64_t _duration = 0;
    int64_t _dts = 0;
};

void addTracks(MediaSinkInterface &muxer) {
    static const string sps("\x67\x42\xC0\x1F\xDA\x01\x40\x16\xE8\x40\x00\x00\x03\x00\x40\x00\x00\x0F\x23\xC6\x0C\xA8", 22);
    static const string pps("\x68\xCE\x3C\x80", 4);
    auto video = std::make_shared<H264Track>(sps, pps, 0, 0);
    auto audio = std::make_shared<AACTrack>(string("\x12\x10", 2));
    video->setIndex(kVideo);
    audio->setIndex(kAudio);
    muxer.addTrack(video);
    muxer.addTrack(audio);
    muxer.addTrackCompleted();
}

void inputVideo(MediaSinkInterface &muxer, int64_t dts, bool key) {
    auto data = key ? string("\x00\x00\x00\x01\x65\x88\x84", 7) : string("\x00\x00\x00\x01\x41\x9A\x24", 7);
    auto frame = Factory::getFrameFromBuffer(CodecH264, std::make_shared<BufferString>(std::move(data)), dts, dts);
    frame->setIndex(kVideo);
    muxer.inputFrame(frame);
}

void inputAudio(MediaSinkInterface &muxer, int64_t dts) {
    // 带adts头的aac
    // The aac with an adts header
    auto frame = Factory::getFrameFromBuffer(CodecAAC, std::make_shared<BufferString>(string("\xFF\xF1\x50\x80\x01\x7F\xFC\x21\x10\x04\x60", 11)), dts, dts);
    frame->setIndex(kAudio);
    muxer.inputFrame(frame);
}

void check(bool ok, const string &what) {
    if (!ok) {
        throw runtime_error(what);
    }
}

// 首个关键帧之后，先输出缓存的更早的音频，与MediaSink就绪时逐个track输出缓存一致
// The earlier audio in the cache is output after the first key frame, the same as MediaSink which outputs the cache track by track once ready
void inputLateVideo(MediaSinkInterface &muxer) {
    addTracks(muxer);
    inputVideo(muxer, 1800, true);
    for (int64_t dts = 1000; dts < 1800; dts += 20) {
        inputAudio(muxer, dts);
    }
}

void checkNoGap(const vector<Sample> &video, size_t count, const string &name) {
    check(video.size() >= count, name + ": too few video frames: " + to_string(video.size()));
    for (size_t i = 1; i < count; ++i) {
        auto step = video[i].dts - video[i - 1].dts;
        check(step > 0 && step <= video[i - 1].duration, name + ": step " + to_string(step) + "ms, duration " + to_string(video[i - 1].duration)
              + "ms before video frame " + to_string(i));
    }
}

void testSyncJump() {
    LiveMuxer muxer;
    inputLateVideo(muxer);

    // 第一帧等第二帧时，音频照常输出
    // The audio is output as usual while the first frame waits for the second one
    inputVideo(muxer, 1840, false);
    inputAudio(muxer, 1800);
    auto audio_segments = muxer.audio_segments;
    inputAudio(muxer, 1820);
    check(muxer.video.empty() && muxer.audio_segments == audio_segments + 1, "sync jump: the audio is delayed");

    inputVideo(muxer, 1880, false);
    inputAudio(muxer, 1840);
    check(muxer.video.size() == 2, "sync jump: the first frame is not output together with the second one");
    check(muxer.video[1].dts - muxer.video[0].dts > 300, "sync jump: the video timestamp does not jump");

    for (int64_t dts = 1920; dts < 2400; dts += 40) {
        inputVideo(muxer, dts, false);
    }
    checkNoGap(muxer.video, muxer.video.size(), "sync jump");
}

void testLowFrameRate() {
    LiveMuxer muxer;
    inputLateVideo(muxer);
    // 视频间隔超过300毫秒时，每帧都要重新同步，因此时间戳每帧都会跳，此时每帧也最多等一帧
    // If the interval of the video exceeds 300ms, it is synchronized again at each frame, so the timestamp jumps at each frame. Each frame still
    // waits for one frame at most in this case
    for (int i = 1; i < 10; ++i) {
        inputVideo(muxer, 1800 + i * 500, false);
        for (int j = 0; j < 25; ++j) {
            inputAudio(muxer, 1300 + i * 500 + j * 20);
        }
        // 最多有两帧尚未输出: 合并器中的一帧和等待的一帧
        // Two frames are not output at most: the one in the merger and the waiting one
        check((int)muxer.video.size() + 2 >= i + 1, "low frame rate: " + to_string(i + 1) + " frames input, " + to_string(muxer.video.size()) + " output");
    }
    // 第一帧等到的第二帧自己也需要等时，仍应一起输出
    // The first frame should still be output together with the second one even if the second one needs to wait too
    checkNoGap(muxer.video, 2, "low frame rate");
}

void testNoJump() {
    LiveMuxer muxer;
    addTracks(muxer);
    for (int i = 0; i < 25; ++i) {
        inputVideo(muxer, 1000 + i * 40, i == 0);
        inputAudio(muxer, 1000 + i * 40);
        inputAudio(muxer, 1020 + i * 40);
        // 只有合并器中的一帧尚未输出
        // Only the one in the merger is not output yet
        check((int)muxer.video.size() == i, "no jump: " + to_string(i + 1) + " frames input, " + to_string(muxer.video.size()) + " output");
    }
}

void testRecord() {
    auto path = exeDir() + "test_fmp4_first_segment.mp4";
    {
        MP4Muxer muxer;
        muxer.openMP4(path);
        inputLateVideo(muxer);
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
    for (auto test : { testSyncJump, testLowFrameRate, testNoJump, testRecord }) {
        try {
            test();
        } catch (std::exception &ex) {
            cerr << "test_fmp4_first_segment failed: " << ex.what() << endl;
            ret = 1;
        }
    }
#endif // ENABLE_MP4
    return ret;
}
