/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#if defined(ENABLE_MP4)

#include <limits>

#include "MP4Muxer.h"
#include "Common/config.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

static constexpr int kMaxMovVideoDimension = (std::numeric_limits<int>::max)() >> 16;

static bool isMovVideoDimensionSafe(int width, int height) {
    // libmov 将有符号 int 类型的视频宽高左移 16 位写入 16.16 定点数字段，超出此范围会触发未定义行为。
    // libmov shifts signed int video dimensions left by 16 for a 16.16 fixed-point field; values outside this range cause undefined behavior.
    return width >= 0 && height >= 0 &&
           width <= kMaxMovVideoDimension && height <= kMaxMovVideoDimension;
}

MP4Muxer::~MP4Muxer() {
    try {
        closeMP4();
    } catch (std::exception &e) {
        WarnL << e.what();
    }
}

void MP4Muxer::openMP4(const string &file) {
    closeMP4();
    _file_name = file;
    _mp4_file = std::make_shared<MP4FileDisk>();
    _mp4_file->openFile(_file_name.data(), "wb+");
}

MP4FileIO::Writer MP4Muxer::createWriter() {
    GET_CONFIG(bool, mp4FastStart, Record::kFastStart);
    GET_CONFIG(bool, recordEnableFmp4, Record::kEnableFmp4);
    return _mp4_file->createWriter(mp4FastStart ? MOV_FLAG_FASTSTART : 0, recordEnableFmp4);
}

void MP4Muxer::closeMP4() {
    MP4MuxerInterface::resetTracks();
    _mp4_file = nullptr;
}

void MP4Muxer::resetTracks() {
    MP4MuxerInterface::resetTracks();
    openMP4(_file_name);
}

/////////////////////////////////////////// MP4MuxerInterface /////////////////////////////////////////////

void MP4MuxerInterface::saveSegment() {
    mp4_writer_save_segment(_mov_writter.get());
}

void MP4MuxerInterface::initSegment() {
    mp4_writer_init_segment(_mov_writter.get());
}

bool MP4MuxerInterface::haveVideo() const {
    return _have_video;
}

Buffer::Ptr MP4MuxerInterface::getPendingVideo(int index) const {
    auto it = _tracks.find(index);
    return it != _tracks.end() && it->second.video ? it->second.pending : nullptr;
}

uint64_t MP4MuxerInterface::getDuration() const {
    uint64_t ret = 0;
    for (auto &pr : _tracks) {
        if (pr.second.stamp.getRelativeStamp() > (int64_t)ret) {
            ret = pr.second.stamp.getRelativeStamp();
        }
    }
    return ret;
}

void MP4MuxerInterface::resetTracks() {
    _started = false;
    _have_video = false;
    _mov_writter = nullptr;
    _tracks.clear();
    _stamp_sync = StampSync();
}

void MP4MuxerInterface::flush() {
    for (auto &pr : _tracks) {
        pr.second.merger.flush();
    }
}

bool MP4MuxerInterface::inputFrame(const Frame::Ptr &frame) {
    auto it = _tracks.find(frame->getIndex());
    if (it == _tracks.end()) {
        // 该Track不存在或初始化失败  [AUTO-TRANSLATED:316597dc]
        // This Track does not exist or initialization failed
        return false;
    }

    if (!_started) {
        // 该逻辑确保含有视频时，第一帧为关键帧  [AUTO-TRANSLATED:04f177fb]
        // This logic ensures that the first frame is a keyframe when there is video
        if (_have_video && !frame->keyFrame()) {
            // 含有视频，但是不是关键帧，那么前面的帧丢弃  [AUTO-TRANSLATED:5f0ba99e]
            // Contains video, but not a keyframe, then the previous frames are discarded
            return false;
        }
        // 开始写文件  [AUTO-TRANSLATED:bc3f11e2]
        // Start writing the file
        _started = true;
    }

    // fmp4封装超过一定I帧间隔，强制刷新segment，防止内存上涨  [AUTO-TRANSLATED:0be6ef15]
    // fmp4 encapsulation exceeds a certain I-frame interval, force refresh segment to prevent memory increase
    if (frame->getTrackType() == TrackVideo && _mov_writter->fmp4) {
        if (frame->keyFrame()) {
            _non_iframe_video_count = 0;
        } else {
            _non_iframe_video_count++;
        }

        if (_non_iframe_video_count > 200) {
            saveSegment();
            _non_iframe_video_count = 0;
        }
    }

    // mp4文件时间戳需要从0开始  [AUTO-TRANSLATED:c963b841]
    // The mp4 file timestamp needs to start from 0
    auto &track = it->second;
    switch (frame->getCodecId()) {
        case CodecH264:
        case CodecH265: {
            // 这里的代码逻辑是让SPS、PPS、IDR这些时间戳相同的帧打包到一起当做一个帧处理，  [AUTO-TRANSLATED:edf57c32]
            // The code logic here is to package frames with the same timestamp, such as SPS, PPS, and IDR, as one frame,
            track.merger.inputFrame(frame, [this, &track](uint64_t dts, uint64_t pts, const Buffer::Ptr &buffer, bool have_idr) {
                writeFrame(track, buffer->data(), buffer->size(), dts, pts, have_idr);
            });
            break;
        }

        default: {
            writeFrame(track, frame->data() + frame->prefixSize(), frame->size() - frame->prefixSize(), frame->dts(), frame->pts(), frame->keyFrame());
            break;
        }
    }
    return true;
}

void MP4MuxerInterface::writeFrame(MP4Track &track, const char *data, size_t size, uint64_t dts, uint64_t pts, bool key_frame) {
    int64_t dts_out, pts_out;
    track.stamp.revise(dts, pts, dts_out, pts_out);
    auto flags = key_frame ? MOV_AV_FLAG_KEYFREAME : 0;
    // 单独输出一帧时，其时长为与上一帧的间隔(首帧为0)
    // The duration of a frame output alone is the interval from the previous one (0 for the first frame)
    auto duration = track.last_dts < 0 ? 0 : dts_out - track.last_dts;
    track.last_dts = dts_out;

    auto waited = track.pending != nullptr;
    if (waited) {
        mp4_writer_write(_mov_writter.get(), track.track_id, track.pending->data(), track.pending->size(), track.pending_pts, track.pending_dts, track.pending_flags);
        track.pending = nullptr;
    }

    if (_segment_per_frame) {
        // 音视频同步在本帧之后才生效时，下一帧的时间戳会向前跳，其间隔为跳变加上正常间隔，超过本帧时长的两倍时mse播放器认为有空洞。
        // 间隔超过300毫秒的低帧率视频每帧都会重新同步(见Stamp)，正常间隔已包含在跳变中
        // If the audio and video synchronization takes effect after this frame, the timestamp of the next frame jumps forward, and its interval is the
        // jump plus the normal interval. Mse players regard it as a gap if it exceeds twice the duration of this frame. The low frame rate video
        // whose interval exceeds 300ms is synchronized again at each frame (see Stamp), and the normal interval is included in the jump
        auto jump = !waited && track.stamp.getRelativeStamp() - dts_out > (duration > 300 ? duration * 2 : duration);
        // 与上一帧的时间戳几乎相同
        // The timestamp is almost the same as the previous one
        auto too_short = track.video && dts_out > 0 && duration <= 1;
        if (jump || too_short) {
            // mse播放器会停在空洞处，并丢弃后续画面直到下一个关键帧，所以等下一帧一起输出，使本帧的时长覆盖到下一帧，每帧最多等一帧
            // Mse players stop at the gap and discard the pictures until the next key frame. So output this frame together with the next one to make
            // its duration reach the next one, each frame waits for one frame at most
            track.pending = std::make_shared<BufferString>(string(data, size));
            track.pending_dts = dts_out;
            track.pending_pts = pts_out;
            track.pending_flags = flags;
            return;
        }
    }
    mp4_writer_write(_mov_writter.get(), track.track_id, data, size, pts_out, dts_out, flags);
}

bool MP4MuxerInterface::addTrack(const Track::Ptr &track) {
    if (_tracks.find(track->getIndex()) != _tracks.end()) {
        // 录制可能在所有track就绪前开始，此时已添加的track就绪后会再次添加，忽略之，否则会多出一个没有数据的track
        // The recording may start before all the tracks are ready, then the track already added is added again once it is ready, ignore it,
        // otherwise there is an extra track without data
        return false;
    }

    if (!_mov_writter) {
        _mov_writter = createWriter();
    }
    auto mp4_object = getMovIdByCodec(track->getCodecId());
    if (mp4_object == MOV_OBJECT_NONE) {
        WarnL << "Unsupported codec: " << track->getCodecName();
        return false;
    }

    if (!track->ready()) {
        WarnL << "Track " << track->getCodecName() << " unready";
        return false;
    }

    track->update();

    auto extra = track->getExtraData();
    auto extra_data = extra ? extra->data() : nullptr;
    auto extra_size = extra ? extra->size() : 0;
    if (track->getTrackType() == TrackVideo) {
        auto video_track = dynamic_pointer_cast<VideoTrack>(track);
        CHECK(video_track);
        auto width = video_track->getVideoWidth();
        auto height = video_track->getVideoHeight();
        if (!isMovVideoDimensionSafe(width, height)) {
            WarnL << "Unsafe MP4 video dimensions: " << width << "x" << height
                  << ", safe range for each dimension: [0, " << kMaxMovVideoDimension << "]";
            return false;
        }
        auto track_id = mp4_writer_add_video(_mov_writter.get(), mp4_object, width, height, extra_data, extra_size);
        if (track_id < 0) {
            WarnL << "mp4_writer_add_video failed: " << video_track->getCodecName();
            return false;
        }
        _tracks[track->getIndex()].track_id = track_id;
        _tracks[track->getIndex()].video = true;
        _have_video = true;
        _non_iframe_video_count = 0;
    } else if (track->getTrackType() == TrackAudio) {
        auto audio_track = dynamic_pointer_cast<AudioTrack>(track);
        CHECK(audio_track);
        auto track_id = mp4_writer_add_audio(_mov_writter.get(), mp4_object, audio_track->getAudioChannel(), audio_track->getAudioSampleBit() * audio_track->getAudioChannel(), audio_track->getAudioSampleRate(), extra_data, extra_size);
        if (track_id < 0) {
            WarnL << "mp4_writer_add_audio failed: " << audio_track->getCodecName();
            return false;
        }
        _tracks[track->getIndex()].track_id = track_id;
    }

    // 尝试音视频同步  [AUTO-TRANSLATED:5f8b8040]
    // Try audio and video synchronization
    _stamp_sync.addTrack(track->getTrackType() == TrackVideo, _tracks[track->getIndex()].stamp);
    return true;
}

/////////////////////////////////////////// MP4MuxerMemory /////////////////////////////////////////////

MP4MuxerMemory::MP4MuxerMemory() {
    _memory_file = std::make_shared<MP4FileMemory>();
    _segment_per_frame = true;
}

MP4FileIO::Writer MP4MuxerMemory::createWriter() {
    return _memory_file->createWriter(MOV_FLAG_SEGMENT, true);
}

const string &MP4MuxerMemory::getInitSegment() {
    if (_init_segment.empty()) {
        initSegment();
        saveSegment();
        _init_segment = _memory_file->getAndClearMemory();
    }
    return _init_segment;
}

void MP4MuxerMemory::resetTracks() {
    MP4MuxerInterface::resetTracks();
    _memory_file = std::make_shared<MP4FileMemory>();
    _init_segment.clear();
    _before_key_frame = nullptr;
}

bool MP4MuxerMemory::inputFrame(const Frame::Ptr &frame) {
    if (_init_segment.empty()) {
        // 尚未生成init segment  [AUTO-TRANSLATED:b4baa65f]
        // Init segment has not been generated yet
        return false;
    }

    // flush切片  [AUTO-TRANSLATED:c4358dce]
    // Flush segment
    saveSegment();

    auto data = _memory_file->getAndClearMemory();
    if (!data.empty()) {
        // 输出切片数据  [AUTO-TRANSLATED:4bc994c9]
        // Output segment data
        onSegmentData(std::move(data), _last_dst, _key_frame);
        _key_frame = false;
    }

    // only audio all frame is key frame
    if (frame->keyFrame() || !haveVideo()) {
        // 关键帧之前的帧还在等待时(见writeFrame)，等它输出后才能标记关键帧，否则标记之后的第一个画面不是关键帧
        // If the frame before the key frame is still waiting (see writeFrame), the key frame can only be marked after that frame is output,
        // otherwise the first picture after the mark is not a key frame
        _key_index = frame->getIndex();
        _before_key_frame = getPendingVideo(_key_index);
        if (!_before_key_frame) {
            _key_frame = true;
        }
    }
    auto last_dts = _last_dst;
    if (frame->getTrackType() == TrackVideo || !haveVideo()) {
        _last_dst = frame->dts();
    }

    auto ret = MP4MuxerInterface::inputFrame(frame);
    if (_before_key_frame && _before_key_frame != getPendingVideo(_key_index)) {
        // 关键帧之前的帧已写入，单独输出它；它自己是关键帧时，其标记可能尚未输出
        // The frame before the key frame has been written, output it alone. If it is also a key frame, its mark may not be output yet
        if (getPendingVideo(_key_index)) {
            // 关键帧自己也在等待，尚未写入，因此还没有触发生成分片
            // The key frame is also waiting and not written yet, so the fragment is not generated by it
            saveSegment();
        }
        onSegmentData(_memory_file->getAndClearMemory(), last_dts, _key_frame);
        _before_key_frame = nullptr;
        _key_frame = true;
    }
    return ret;
}

} // namespace mediakit
#endif // defined(ENABLE_MP4)
