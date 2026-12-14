// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm> // std::max, std::min
#include <cerrno>
#include <limits>
#include <string>
#include "core/libraries/avplayer/avplayer_file_streamer.h"

extern "C" {
#include <libavformat/avio.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
}

#ifdef GOW3_EMBEDDED_HOST
extern "C" int runtime_guest_stop_requested(void);
#endif

constexpr u32 AVPLAYER_AVIO_BUFFER_SIZE = 4096;

namespace Libraries::AvPlayer {

AvPlayerFileStreamer::AvPlayerFileStreamer(const AvPlayerFileReplacement& file_replacement)
    : m_file_replacement(file_replacement) {}

AvPlayerFileStreamer::~AvPlayerFileStreamer() {
    if (m_avio_context != nullptr) {
        // FFmpeg may replace the original custom buffer. Free the current
        // buffer explicitly before destroying the AVIO context.
        av_freep(&m_avio_context->buffer);
        avio_context_free(&m_avio_context);
    }
    if (m_file_replacement.close != nullptr && m_fd >= 0) {
        const auto close = m_file_replacement.close;
        const auto ptr = m_file_replacement.object_ptr;
        close(ptr);
    }
}

bool AvPlayerFileStreamer::Init(std::string_view path) {
    const auto ptr = m_file_replacement.object_ptr;
    const std::string filename(path);
    m_fd = m_file_replacement.open(ptr, filename.c_str());
    if (m_fd < 0) {
        return false;
    }
    m_file_size = m_file_replacement.size(ptr);
    // AVIO seek offsets and reported sizes must fit its signed 64-bit ABI.
    if(m_file_size>static_cast<u64>(std::numeric_limits<s64>::max())) return false;
#ifdef GOW3_EMBEDDED_HOST
    if(runtime_guest_stop_requested()) return false;
#endif
    const auto avio_buffer = reinterpret_cast<u8*>(av_malloc(AVPLAYER_AVIO_BUFFER_SIZE));
    if(!avio_buffer) return false;
    m_avio_context =
        avio_alloc_context(avio_buffer, AVPLAYER_AVIO_BUFFER_SIZE, 0, this,
                           &AvPlayerFileStreamer::ReadPacket, nullptr, &AvPlayerFileStreamer::Seek);
    if(!m_avio_context) {
        av_free(avio_buffer);
        return false;
    }
    return true;
}

void AvPlayerFileStreamer::Reset() {
    m_position = 0;
}

s32 AvPlayerFileStreamer::ReadPacket(void* opaque, u8* buffer, s32 size) {
#ifdef GOW3_EMBEDDED_HOST
    if (runtime_guest_stop_requested()) return AVERROR_EXIT;
#endif
    const auto self = reinterpret_cast<AvPlayerFileStreamer*>(opaque);
    if(!buffer || size<=0) return AVERROR(EINVAL);
    if (self->m_position >= self->m_file_size) {
        return AVERROR_EOF;
    }
    size=static_cast<s32>(std::min(static_cast<u64>(size),
                                  self->m_file_size-self->m_position));
    const auto read_offset = self->m_file_replacement.read_offset;
    const auto ptr = self->m_file_replacement.object_ptr;
    const auto bytes_read = read_offset(ptr, buffer, self->m_position, size);
    if (bytes_read < 0) return bytes_read;
    // A guest callback reporting more bytes than the supplied buffer must
    // not advance the cursor or expose an oversized packet to FFmpeg.
    if (bytes_read > size) return AVERROR(EIO);
    if (bytes_read == 0) {
        return AVERROR_EOF;
    }
    self->m_position += bytes_read;
    return bytes_read;
}

s64 AvPlayerFileStreamer::Seek(void* opaque, s64 offset, int whence) {
#ifdef GOW3_EMBEDDED_HOST
    if (runtime_guest_stop_requested()) return AVERROR_EXIT;
#endif
    const auto self = reinterpret_cast<AvPlayerFileStreamer*>(opaque);
    if (whence & AVSEEK_SIZE) {
        return self->m_file_size;
    }

    whence &= ~AVSEEK_FORCE;
    u64 base=0;
    if(whence==SEEK_CUR) base=self->m_position;
    else if(whence==SEEK_END) base=self->m_file_size;
    else if(whence!=SEEK_SET) return AVERROR(EINVAL);
    // Clamp without signed overflow, including INT64_MIN.
    if(offset<0) {
        const u64 distance=static_cast<u64>(-(offset+1))+1;
        self->m_position=distance>base ? 0 : base-distance;
    } else {
        const u64 distance=static_cast<u64>(offset);
        self->m_position=base+std::min(distance,self->m_file_size-base);
    }
    return static_cast<s64>(self->m_position);
}

} // namespace Libraries::AvPlayer
