/**
 * @file        tests/unit/kernel/xma_context_mp3_test.cpp
 * @brief       The MP3 passthrough packets of an XMA context come out as sound
 *
 * A passthrough wave bank carries the frames of an MP3 file and the runtime's own FFmpeg decodes
 * them. An FFmpeg configuration without the MP3 decoder builds and links all the same, and every
 * such stream plays as silence, so this decodes a real stream on whatever platform it is built for.
 *
 * The functions are private. The test reaches them the way xma_context_frames_test.cpp does.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <thread>
#include <vector>

#include "kernel/xma/context.h"
#include "kernel/xma/decoder.h"
#include <rex/kernel/heap.h>

#include "../kernel/kernel_fixture.h"
#include "kernel/title_state.h"

using rex::kernel::XMAContext;

namespace {

// Names a private member through the friend function that an explicit instantiation defines.
template <typename Tag, typename Tag::type Member>
struct Access {
  friend typename Tag::type Get(Tag) { return Member; }
};

struct AppendMp3PayloadTag {
  using type = void (XMAContext::*)(const rex::u8*);
  friend type Get(AppendMp3PayloadTag);
};
struct DrainMp3FramesTag {
  using type = bool (XMAContext::*)();
  friend type Get(DrainMp3FramesTag);
};
struct PcmQueueTag {
  using type = std::array<rex::u8, XMAContext::kPcmQueueBytes> XMAContext::*;
  friend type Get(PcmQueueTag);
};
struct PcmQueueBytesTag {
  using type = rex::u32 XMAContext::*;
  friend type Get(PcmQueueBytesTag);
};

template struct Access<AppendMp3PayloadTag, &XMAContext::AppendMp3Payload>;
template struct Access<DrainMp3FramesTag, &XMAContext::DrainMp3Frames>;
template struct Access<PcmQueueTag, &XMAContext::pcm_queue_>;
template struct Access<PcmQueueBytesTag, &XMAContext::pcm_queue_bytes_>;

// A tenth of a second of MPEG-1 Layer III, 44.1 kHz stereo at 96 kbps: a 440 Hz tone on the left
// and silence on the right. Made with
//   ffmpeg -f lavfi -i sine=frequency=440 ... -c:a libmp3lame -b:a 96k -joint_stereo 0
//   -reservoir 0 -write_xing 0 -id3v2_version 0
constexpr rex::u8 kTone[] = {
    0xFF, 0xFB, 0x70, 0x04, 0x00, 0x00, 0x02, 0x29, 0x0B, 0xD4, 0x1D, 0x60, 0x60, 0x00,
    0x00, 0x00, 0x0D, 0x20, 0xA0, 0x00, 0x01, 0x0C, 0xCC, 0xAB, 0x40, 0x39, 0xD6, 0x80,
    0x00, 0x00, 0x00, 0x34, 0x83, 0x00, 0x00, 0x00, 0x0A, 0x6D, 0x6E, 0xD8, 0xB3, 0x65,
    0xB7, 0x45, 0x36, 0xFD, 0x55, 0x00, 0x02, 0x33, 0x20, 0xCC, 0x22, 0xF8, 0x34, 0xF7,
    0xFD, 0xCB, 0x72, 0xDD, 0xF8, 0x7E, 0x37, 0x4F, 0x6D, 0x11, 0x00, 0x10, 0x10, 0x0C,
    0x2C, 0x1F, 0x07, 0xF2, 0x80, 0x81, 0xCC, 0x4E, 0x1F, 0xE0, 0x86, 0xEE, 0x03, 0x7E,
    0x5D, 0xDD, 0x3E, 0xEE, 0x9F, 0x73, 0xA5, 0x01, 0x30, 0xFE, 0x1F, 0x04, 0x1D, 0x50,
    0x0C, 0x3F, 0xA4, 0x10, 0xE9, 0xF7, 0x74, 0x80, 0x04, 0x06, 0x28, 0x95, 0x06, 0x2E,
    0xFE, 0x80, 0xC0, 0x40, 0xC7, 0xDC, 0x78, 0x48, 0x0C, 0x32, 0x75, 0x1C, 0x37, 0xE8,
    0xBF, 0x30, 0x24, 0x1E, 0x3A, 0xD0, 0x58, 0x4F, 0xF3, 0xD2, 0x83, 0x02, 0xC0, 0x02,
    0x61, 0xB8, 0x30, 0x60, 0xA8, 0x30, 0x89, 0x5D, 0x7E, 0xB6, 0x00, 0x51, 0x00, 0x0C,
    0xAB, 0x80, 0x04, 0xA1, 0x36, 0x04, 0xEB, 0xF0, 0x3D, 0x84, 0xF4, 0x2F, 0x21, 0x69,
    0xFF, 0x1D, 0xC3, 0x0C, 0x25, 0xC4, 0x88, 0xF5, 0xFF, 0xC7, 0x09, 0x38, 0x7B, 0x0F,
    0x63, 0x12, 0xEF, 0xFF, 0x97, 0x4C, 0x8B, 0xC5, 0xE4, 0x4B, 0xA5, 0xDF, 0xE0, 0xD0,
    0x54, 0x15, 0x11, 0x1E, 0xFF, 0x58, 0x2A, 0x22, 0x0A, 0x82, 0xA2, 0x24, 0xC4, 0x14,
    0xD4, 0x53, 0x32, 0xE3, 0x13, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFB, 0x72, 0x04, 0x00, 0x00, 0xF2, 0x13, 0x15,
    0x52, 0xEF, 0x70, 0x40, 0x0C, 0x00, 0x00, 0x0D, 0x20, 0xE0, 0x00, 0x01, 0x0C, 0xB4,
    0xA1, 0x29, 0xAF, 0x6C, 0x66, 0xC0, 0x00, 0x00, 0x34, 0x80, 0x00, 0x00, 0x04, 0x20,
    0x00, 0x05, 0xA3, 0x6B, 0x6C, 0x88, 0x00, 0xD2, 0x5A, 0x4A, 0x80, 0xB3, 0xC5, 0x0E,
    0x37, 0x4F, 0x5C, 0xD6, 0x05, 0xD3, 0x11, 0x03, 0x41, 0x40, 0x54, 0xBE, 0x4C, 0x65,
    0x36, 0x8D, 0x7F, 0xBF, 0xB6, 0x72, 0x64, 0xFC, 0xC8, 0xAC, 0x24, 0x76, 0xB0, 0xE6,
    0xCA, 0xE1, 0xC4, 0x4A, 0x9B, 0x12, 0x38, 0xC2, 0x50, 0xC1, 0xE4, 0xC3, 0xD3, 0xCF,
    0x15, 0x51, 0xD2, 0xA4, 0xDE, 0xDE, 0xC6, 0x6B, 0x5D, 0xA0, 0x00, 0x00, 0x4A, 0x3D,
    0x2C, 0xB2, 0x20, 0x11, 0x3C, 0xC0, 0x48, 0x05, 0x8C, 0x0D, 0xC1, 0x04, 0xC1, 0xE8,
    0x26, 0x8C, 0x4D, 0xC8, 0x14, 0xE1, 0x6B, 0xFF, 0x4E, 0x09, 0xC8, 0x1C, 0xC4, 0xF0,
    0x2B, 0x0E, 0x25, 0xB4, 0xD0, 0x52, 0xCC, 0xE1, 0x00, 0xCE, 0x5F, 0x4C, 0x74, 0x65,
    0x5C, 0x46, 0xE3, 0x14, 0xF6, 0x11, 0xFF, 0x23, 0x29, 0xF8, 0x10, 0x40, 0xC4, 0x86,
    0x5B, 0xBC, 0x06, 0x84, 0xE9, 0xD3, 0x96, 0x7C, 0x5F, 0x7C, 0xEF, 0xF4, 0x18, 0xD5,
    0x68, 0x94, 0x4C, 0xF2, 0x15, 0x5A, 0xB0, 0x7C, 0x8B, 0x9E, 0x1C, 0x84, 0xDA, 0x82,
    0x23, 0x43, 0xA2, 0x87, 0x18, 0x75, 0xCF, 0x45, 0x9F, 0xB9, 0x7F, 0xFF, 0xE8, 0x4C,
    0x41, 0x4D, 0x45, 0x33, 0x2E, 0x31, 0x30, 0x30, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFB, 0x70,
    0x04, 0x00, 0x00, 0xF2, 0x25, 0x21, 0xD3, 0x6B, 0x87, 0x1B, 0xAC, 0x00, 0x00, 0x0D,
    0x20, 0x00, 0x00, 0x01, 0x0C, 0xDC, 0x59, 0x27, 0xAD, 0xFF, 0x62, 0x40, 0x00, 0x00,
    0x34, 0x80, 0x00, 0x00, 0x04, 0x20, 0x04, 0x0E, 0xDB, 0xEB, 0xB4, 0x8C, 0x00, 0xE5,
    0x35, 0x97, 0x09, 0x4A, 0x40, 0xA2, 0x03, 0x47, 0x6F, 0x8D, 0x16, 0x1E, 0x41, 0x54,
    0xC2, 0x6B, 0x30, 0xF3, 0x59, 0x71, 0x6D, 0x7C, 0x3D, 0x67, 0x33, 0xD3, 0x6A, 0xEE,
    0x8E, 0x10, 0xBE, 0x5B, 0x4F, 0xD0, 0x18, 0xDF, 0x0E, 0xAD, 0x25, 0x1E, 0x11, 0xFC,
    0x78, 0xBA, 0xF4, 0x18, 0x01, 0x28, 0x34, 0xB0, 0x07, 0x78, 0x82, 0x91, 0x94, 0x6F,
    0x2E, 0xB6, 0x10, 0x50, 0x00, 0x00, 0x12, 0x77, 0x6B, 0x24, 0x48, 0x04, 0x00, 0x18,
    0xD8, 0xD9, 0xA2, 0x24, 0x1C, 0x9D, 0x69, 0x82, 0xDC, 0x11, 0xC1, 0x93, 0x7E, 0x8C,
    0x51, 0x93, 0x04, 0x11, 0xE1, 0x82, 0xEA, 0x06, 0x19, 0xD1, 0x3F, 0x1A, 0x62, 0xC1,
    0xA1, 0xA7, 0x9A, 0x04, 0xA1, 0x90, 0x10, 0x29, 0x7C, 0x62, 0x37, 0x49, 0x4F, 0x9F,
    0x3B, 0xFF, 0xFB, 0xFC, 0x72, 0xCB, 0x08, 0xF6, 0x7B, 0xE6, 0xF3, 0xA7, 0xDE, 0x59,
    0xFD, 0x78, 0x4F, 0x93, 0x14, 0x0B, 0x89, 0x08, 0x85, 0x68, 0x00, 0x18, 0x89, 0x87,
    0x8B, 0x34, 0x20, 0xA0, 0x74, 0x20, 0x19, 0x36, 0x2A, 0x44, 0x70, 0xB9, 0x16, 0x78,
    0x64, 0x9B, 0x50, 0xC9, 0xAD, 0x5A, 0x74, 0x2E, 0x94, 0xC4, 0x14, 0xD4, 0x53, 0x32,
    0xE3, 0x13, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xFF, 0xFB, 0x72, 0x04, 0x00, 0x00, 0xF2, 0x04, 0x1A, 0xD3, 0xEB, 0x87,
    0x32, 0xDC, 0x00, 0x00, 0x0D, 0x20, 0x00, 0x00, 0x01, 0x0C, 0xE0, 0x9F, 0x27, 0x55,
    0xE2, 0x80, 0x00, 0x00, 0x00, 0x34, 0x82, 0x80, 0x00, 0x04, 0x20, 0x04, 0x06, 0xC3,
    0xED, 0xAC, 0x8C, 0x00, 0xFE, 0xB8, 0x4F, 0xAA, 0xD2, 0x06, 0x06, 0xCC, 0xEB, 0x8D,
    0x33, 0x80, 0x65, 0x30, 0x96, 0x2B, 0x95, 0x19, 0x76, 0x84, 0xA6, 0x84, 0xA4, 0x91,
    0x14, 0xEF, 0xB3, 0x9B, 0x08, 0xD1, 0x37, 0xFE, 0xDB, 0x63, 0x67, 0x1B, 0x1F, 0xCC,
    0xD2, 0x04, 0xDF, 0x17, 0xAC, 0xA3, 0xD4, 0x61, 0x4E, 0x4C, 0xE9, 0x84, 0x6C, 0x97,
    0x4E, 0xE1, 0x72, 0x59, 0x70, 0x00, 0x1F, 0xEC, 0x92, 0x36, 0x00, 0x2E, 0xA9, 0x80,
    0x78, 0x1C, 0x98, 0x3F, 0x83, 0x59, 0x83, 0x60, 0x8F, 0x18, 0x97, 0x13, 0x21, 0xE1,
    0xC7, 0xFB, 0x9D, 0x53, 0xA9, 0xA9, 0x96, 0x48, 0xF6, 0x98, 0xB8, 0x85, 0x39, 0x83,
    0x28, 0x6C, 0x98, 0x60, 0x85, 0x59, 0x85, 0xC8, 0x55, 0x98, 0x0E, 0x81, 0x8A, 0x7D,
    0xC0, 0xF0, 0xC5, 0x8B, 0x02, 0x04, 0x6D, 0x92, 0xB6, 0x51, 0x01, 0x31, 0x15, 0x21,
    0xD6, 0xC7, 0x34, 0x30, 0xCC, 0x46, 0x91, 0x55, 0xD9, 0x66, 0x74, 0x75, 0x23, 0x78,
    0x80, 0xF5, 0xCE, 0x77, 0xBA, 0x30, 0xAD, 0x65, 0x06, 0x08, 0x77, 0x0E, 0x2E, 0xA7,
    0xB4, 0x92, 0x4D, 0x22, 0x86, 0xFF, 0xFF, 0xFF, 0xF9, 0xD4, 0xC4, 0x14, 0xD4, 0x53,
    0x32, 0xE3, 0x13, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFB, 0x70, 0x04, 0x00, 0x00,
    0x02, 0x2A, 0x15, 0x55, 0xCE, 0x6D, 0x40, 0x00, 0x00, 0x00, 0x0D, 0x20, 0xC0, 0x00,
    0x00, 0x08, 0x6C, 0x31, 0x18, 0x7D, 0x83, 0x00, 0x00, 0x00, 0x00, 0x34, 0x83, 0x80,
    0x00, 0x04, 0x00, 0x0A, 0x00, 0x10, 0x42, 0x04, 0x20, 0x00, 0x00, 0x72, 0x8C, 0x31,
    0xE0, 0xC2, 0x86, 0x0C, 0x53, 0x30, 0xBA, 0xA2, 0x11, 0x21, 0xF4, 0xAA, 0x01, 0x2F,
    0xF3, 0x0E, 0x04, 0x32, 0x12, 0x27, 0x66, 0x2F, 0xE5, 0x98, 0x56, 0x09, 0xDA, 0xB8,
    0x21, 0x88, 0xB9, 0x0F, 0x16, 0xC2, 0xF0, 0x78, 0x4A, 0x83, 0xEF, 0x30, 0x9F, 0x1F,
    0x09, 0x4E, 0xE5, 0xC0, 0x81, 0x00, 0x68, 0x97, 0x01, 0x87, 0xC1, 0x06, 0xFD, 0x00,
    0xFA, 0x10, 0x25, 0x47, 0x2E, 0x4F, 0x63, 0x09, 0x0C, 0xA0, 0x4D, 0x66, 0x62, 0x8A,
    0xAD, 0xEA, 0x47, 0x16, 0x49, 0x92, 0xAD, 0x24, 0x8A, 0x65, 0xD4, 0xEE, 0xCB, 0x93,
    0x0E, 0xDE, 0x34, 0x14, 0x02, 0x12, 0x8B, 0x03, 0x4F, 0x06, 0x83, 0xB0, 0x68, 0xEE,
    0x54, 0x36, 0x54, 0x34, 0xA0, 0x69, 0x40, 0xD3, 0xCA, 0x9D, 0x2A, 0xE9, 0x19, 0xEE,
    0x57, 0xF5, 0x79, 0x2F, 0x96, 0x7F, 0xFF, 0xFF, 0x11, 0x7F, 0x83, 0x50, 0xEA, 0x62,
    0x0A, 0x6A, 0x29, 0x99, 0x71, 0x89, 0x81, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

struct Decoded {
  rex::u32 samples = 0;
  int peak = 0;
};

// Feeds the tone to a fresh context in passthrough packets and takes one channel out of it.
Decoded DecodeTone(rex::u8 channel) {
  // The context holds its queues inline.
  auto context = std::make_unique<XMAContext>();

  constexpr size_t kPayload = XMAContext::kBytesPerPacket - XMAContext::kMp3PacketHeaderBytes;
  for (size_t at = 0; at < std::size(kTone); at += kPayload) {
    const size_t bytes = std::min(kPayload, std::size(kTone) - at);
    std::array<rex::u8, XMAContext::kBytesPerPacket> packet{};
    packet[6] = XMAContext::kPcmCodecMp3;
    packet[7] = channel;
    packet[8] = static_cast<rex::u8>(bytes >> 8);
    packet[9] = static_cast<rex::u8>(bytes);
    std::memcpy(packet.data() + XMAContext::kMp3PacketHeaderBytes, kTone + at, bytes);
    (context.get()->*Get(AppendMp3PayloadTag{}))(packet.data());
    (context.get()->*Get(DrainMp3FramesTag{}))();
  }

  const auto& queue = context.get()->*Get(PcmQueueTag{});
  Decoded decoded;
  decoded.samples = context.get()->*Get(PcmQueueBytesTag{}) / 2;
  for (rex::u32 i = 0; i < decoded.samples; ++i) {
    // Big-endian int16, as the guest reads it.
    const auto sample = static_cast<rex::i16>(queue[i * 2] << 8 | queue[i * 2 + 1]);
    decoded.peak = std::max(decoded.peak, std::abs(static_cast<int>(sample)));
  }
  return decoded;
}

}  // namespace

REX_TEST_CASE("XMAContext decodes MP3 passthrough packets to sound", "[kernel][xma]") {
  const Decoded left = DecodeTone(0);
  CHECK(left.samples >= 4 * XMAContext::kMp3SamplesPerFrame);
  CHECK(left.peak > 8000);

  const Decoded right = DecodeTone(1);
  CHECK(right.samples == left.samples);
  CHECK(right.peak < 300);
}

namespace {

rex::u32 AllocContextMemory(rex::kernel::GuestAddressSpace* memory, rex::u32 size) {
  auto* heap = memory->LookupHeapByType(true, 4096);
  REQUIRE(heap != nullptr);
  rex::u32 address = 0;
  REQUIRE(heap->Alloc(
      size, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &address));
  std::memset(memory->TranslateVirtual(address), 0, size);
  return address;
}

std::array<rex::u8, XMAContext::kBytesPerPacket> Mp3TonePacket() {
  static_assert(sizeof(kTone) <= XMAContext::kBytesPerPacket - XMAContext::kMp3PacketHeaderBytes);
  std::array<rex::u8, XMAContext::kBytesPerPacket> packet{};
  packet[0] = 'L';
  packet[1] = 'P';
  packet[2] = 'C';
  packet[3] = 'M';
  packet[4] = static_cast<rex::u8>(XMAContext::kMp3SamplesPerFrame >> 8);
  packet[5] = static_cast<rex::u8>(XMAContext::kMp3SamplesPerFrame);
  packet[6] = XMAContext::kPcmCodecMp3;
  packet[7] = 0;
  packet[8] = static_cast<rex::u8>(sizeof(kTone) >> 8);
  packet[9] = static_cast<rex::u8>(sizeof(kTone));
  std::memcpy(packet.data() + XMAContext::kMp3PacketHeaderBytes, kTone, sizeof(kTone));
  return packet;
}

std::atomic<bool> g_work_hook_entered{false};
std::atomic<bool> g_work_hook_release{false};

void WaitAtWorkPreLockHook() {
  g_work_hook_entered.store(true, std::memory_order_release);
  while (!g_work_hook_release.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
}

struct WorkHookGuard {
  ~WorkHookGuard() {
    g_work_hook_release.store(true, std::memory_order_release);
    XMAContext::SetWorkPreLockHookForTesting(nullptr);
  }
};

}  // namespace

REX_TEST_CASE("An XMA context disabled while a kick waits for its lock does not decode",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto decoder = std::make_unique<rex::kernel::XMADecoder>(
      StateOf(fixture.GetRuntime()).GetFunctionDispatcher());
  REQUIRE(decoder->Setup() == rex::kernel::X_STATUS_SUCCESS);
  decoder->Pause();
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = decoder->AllocateContext();
  REQUIRE(ctx_addr != 0);
  const rex::u32 ctx_phys = memory->GetPhysicalAddress(ctx_addr);
  REQUIRE(ctx_phys != UINT32_MAX);
  const rex::u32 in_addr = AllocContextMemory(memory, XMAContext::kBytesPerPacket);
  constexpr rex::u32 kOutBytes = 31 * XMAContext::kOutputBytesPerBlock;
  const rex::u32 out_addr = AllocContextMemory(memory, kOutBytes);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);
  const auto packet = Mp3TonePacket();
  std::memcpy(memory->TranslateVirtual(in_addr), packet.data(), packet.size());

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 31;
  init.output_buffer_read_offset = 0;
  init.output_buffer_write_offset = 0;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 1;
  init.sample_rate = 2;
  init.is_stereo = 0;
  init.current_buffer = 0;
  init.error_status = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));

  // The clear register resets a filled context before the kick.
  REQUIRE(decoder->SignalContext(rex::kernel::XMARegister::Context0Clear * 4, ctx_phys));
  rex::kernel::XMA_CONTEXT_DATA cleared(memory->TranslateVirtual(ctx_addr));
  CHECK(cleared.input_buffer_0_valid == 0);
  CHECK(cleared.output_buffer_valid == 0);
  CHECK(cleared.input_buffer_read_offset == XMAContext::kBitsPerPacketHeader);
  init.Store(memory->TranslateVirtual(ctx_addr));

  g_work_hook_entered.store(false, std::memory_order_release);
  g_work_hook_release.store(false, std::memory_order_release);
  WorkHookGuard reset_hook;
  XMAContext::SetWorkPreLockHookForTesting(WaitAtWorkPreLockHook);

  std::atomic<bool> kick_ok{false};
  std::atomic<bool> kick_done{false};
  std::thread kicker([&] {
    kick_ok.store(decoder->SignalContext(rex::kernel::XMARegister::Context0Kick * 4, ctx_phys),
                  std::memory_order_release);
    kick_done.store(true, std::memory_order_release);
  });
  bool reached_hook = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!(reached_hook = g_work_hook_entered.load(std::memory_order_acquire)) &&
         !kick_done.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  if (!reached_hook) {
    g_work_hook_release.store(true, std::memory_order_release);
    kicker.join();
    XMAContext::SetWorkPreLockHookForTesting(nullptr);
    FAIL("step 'kick enters Work pre-lock hook': Kick returned without reaching the hook");
  }
  const bool lock_ok = decoder->SignalContext(rex::kernel::XMARegister::Context0Lock * 4, ctx_phys);
  g_work_hook_release.store(true, std::memory_order_release);
  kicker.join();
  CHECK(lock_ok);
  CHECK(kick_ok.load(std::memory_order_acquire));
  XMAContext::SetWorkPreLockHookForTesting(nullptr);

  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.output_buffer_write_offset == 0);
  bool sound = false;
  const rex::u8* out = memory->TranslateVirtual<rex::u8*>(out_addr);
  for (rex::u32 i = 0; i < kOutBytes; ++i) {
    if (out[i] != 0) sound = true;
  }
  CHECK_FALSE(sound);
}

REX_TEST_CASE("A released XMA context forgets its enabled bit across reallocation",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocContextMemory(memory, sizeof(rex::kernel::XMA_CONTEXT_DATA));
  XMAContext context;
  REQUIRE(context.Setup(0, memory, ctx_addr) == 0);
  const rex::u32 in_addr = AllocContextMemory(memory, XMAContext::kBytesPerPacket);
  constexpr rex::u32 kOutBytes = 31 * XMAContext::kOutputBytesPerBlock;
  const rex::u32 out_addr = AllocContextMemory(memory, kOutBytes);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);
  const auto packet = Mp3TonePacket();
  std::memcpy(memory->TranslateVirtual(in_addr), packet.data(), packet.size());

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 31;
  init.output_buffer_read_offset = 0;
  init.output_buffer_write_offset = 0;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 1;
  init.sample_rate = 2;
  init.is_stereo = 0;
  init.current_buffer = 0;
  init.error_status = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));
  context.SetAllocated(true);
  context.Enable();

  g_work_hook_entered.store(false, std::memory_order_release);
  g_work_hook_release.store(false, std::memory_order_release);
  WorkHookGuard reset_hook;
  XMAContext::SetWorkPreLockHookForTesting(WaitAtWorkPreLockHook);
  std::atomic<bool> work_done{false};
  std::atomic<bool> work_result{false};
  std::thread worker([&] {
    work_result.store(context.Work(), std::memory_order_release);
    work_done.store(true, std::memory_order_release);
  });
  bool reached_hook = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!(reached_hook = g_work_hook_entered.load(std::memory_order_acquire)) &&
         !work_done.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  if (!reached_hook) {
    g_work_hook_release.store(true, std::memory_order_release);
    worker.join();
    XMAContext::SetWorkPreLockHookForTesting(nullptr);
    FAIL("the worker did not reach the Work pre-lock hook");
    return;
  }

  // Release and allocate again while the worker still holds the old enabled bit.
  context.Release();
  CHECK_FALSE(context.IsAllocated());
  CHECK_FALSE(context.IsEnabled());
  context.SetAllocated(true);
  CHECK_FALSE(context.IsEnabled());
  g_work_hook_release.store(true, std::memory_order_release);
  worker.join();
  CHECK(work_done.load(std::memory_order_acquire));
  CHECK_FALSE(work_result.load(std::memory_order_acquire));
  XMAContext::SetWorkPreLockHookForTesting(nullptr);
  const rex::kernel::XMA_CONTEXT_DATA after_release(memory->TranslateVirtual(ctx_addr));
  CHECK(after_release.output_buffer_write_offset == 0);
  bool sound = false;
  const rex::u8* out = memory->TranslateVirtual<rex::u8*>(out_addr);
  for (rex::u32 i = 0; i < kOutBytes; ++i) {
    if (out[i] != 0) sound = true;
  }
  CHECK_FALSE(sound);

  // One new kick after reallocation decodes again.
  init.Store(memory->TranslateVirtual(ctx_addr));
  context.Enable();
  CHECK(context.Work());
  const rex::kernel::XMA_CONTEXT_DATA after_kick(memory->TranslateVirtual(ctx_addr));
  CHECK(after_kick.output_buffer_write_offset != 0);
}

namespace {

constexpr rex::u32 kPairChunkPackets = 2;
constexpr rex::u32 kPairChunkBytes = kPairChunkPackets * XMAContext::kBytesPerPacket;
constexpr rex::u32 kPairOutBlocks = 16;
constexpr rex::u32 kPairOutBytes = kPairOutBlocks * XMAContext::kOutputBytesPerBlock;
constexpr size_t kPairChunkCount = 4;

struct PairSide {
  std::unique_ptr<XMAContext> ctx;
  rex::u32 ctx_addr = 0, out_addr = 0, out_phys = 0;
  std::array<rex::u32, 2> in_addr{}, in_phys{};
  int next_chunk = 0;
  std::vector<rex::u8> history;
};

struct PairPolicy {
  bool mix = true, refill = true, kick = true, attach_only_when_empty = false;
  int max_attach = 2;
};

PairSide MakePairSide(rex::kernel::GuestAddressSpace* memory, rex::u32 id) {
  PairSide side;
  side.ctx_addr = AllocContextMemory(memory, sizeof(rex::kernel::XMA_CONTEXT_DATA));
  side.ctx = std::make_unique<XMAContext>();
  REQUIRE(side.ctx->Setup(id, memory, side.ctx_addr) == 0);
  side.ctx->SetAllocated(true);
  for (size_t slot = 0; slot < 2; ++slot) {
    side.in_addr[slot] = AllocContextMemory(memory, kPairChunkBytes);
    side.in_phys[slot] = memory->GetPhysicalAddress(side.in_addr[slot]);
    REQUIRE(side.in_phys[slot] != UINT32_MAX);
  }
  side.out_addr = AllocContextMemory(memory, kPairOutBytes);
  side.out_phys = memory->GetPhysicalAddress(side.out_addr);
  REQUIRE(side.out_phys != UINT32_MAX);
  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(side.ctx_addr));
  init.output_buffer_ptr = side.out_phys;
  init.output_buffer_block_count = kPairOutBlocks;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 1;
  init.sample_rate = 2;
  init.Store(memory->TranslateVirtual(side.ctx_addr));
  return side;
}

std::vector<std::vector<rex::u8>> MakeMp3Chunks() {
  std::vector<rex::u8> stream;
  for (int i = 0; i < 10; ++i) stream.insert(stream.end(), std::begin(kTone), std::end(kTone));
  constexpr size_t kPayload = XMAContext::kBytesPerPacket - XMAContext::kMp3PacketHeaderBytes;
  std::vector<std::vector<rex::u8>> chunks(kPairChunkCount, std::vector<rex::u8>(kPairChunkBytes));
  size_t at = 0;
  for (auto& chunk : chunks) {
    for (rex::u32 i = 0; i < kPairChunkPackets; ++i) {
      rex::u8* p = chunk.data() + size_t{i} * XMAContext::kBytesPerPacket;
      const size_t n = std::min(kPayload, stream.size() - at);
      std::memcpy(p, "LPCM", 4);
      p[4] = static_cast<rex::u8>(XMAContext::kMp3SamplesPerFrame >> 8);
      p[5] = static_cast<rex::u8>(XMAContext::kMp3SamplesPerFrame);
      p[6] = XMAContext::kPcmCodecMp3;
      p[8] = static_cast<rex::u8>(n >> 8);
      p[9] = static_cast<rex::u8>(n);
      std::memcpy(p + XMAContext::kMp3PacketHeaderBytes, stream.data() + at, n);
      at += n;
    }
  }
  return chunks;
}

size_t PairTick(PairSide& side, rex::kernel::GuestAddressSpace* memory,
                const std::vector<std::vector<rex::u8>>& chunks, const PairPolicy& policy) {
  auto* ctx_data = memory->TranslateVirtual(side.ctx_addr);
  rex::kernel::XMA_CONTEXT_DATA data(ctx_data);
  size_t drained = 0;
  const rex::u32 capacity = data.output_buffer_block_count;
  if (policy.mix && capacity) {
    const rex::u32 read = data.output_buffer_read_offset;
    const rex::u32 write = data.output_buffer_write_offset;
    const bool full = data.output_buffer_valid == 0;
    const rex::u32 blocks =
        full ? capacity : (write >= read ? write - read : capacity - read + write);
    const rex::u8* out = memory->TranslateVirtual<rex::u8*>(side.out_addr);
    for (rex::u32 b = 0; b < blocks; ++b) {
      const rex::u8* block = out + ((read + b) % capacity) * XMAContext::kOutputBytesPerBlock;
      side.history.insert(side.history.end(), block, block + XMAContext::kOutputBytesPerBlock);
    }
    if (blocks) data.output_buffer_read_offset = (read + blocks) % capacity;
    if (blocks || full) data.output_buffer_valid = 1;
    drained = blocks;
  }
  const bool had_valid = data.input_buffer_0_valid || data.input_buffer_1_valid;
  if (policy.refill && (!policy.attach_only_when_empty || !had_valid)) {
    int attached = 0;
    for (int slot = 0; slot < 2 && attached < policy.max_attach; ++slot) {
      const bool valid =
          slot == 0 ? data.input_buffer_0_valid != 0 : data.input_buffer_1_valid != 0;
      if (valid || side.next_chunk >= static_cast<int>(chunks.size())) continue;
      std::memcpy(memory->TranslateVirtual<rex::u8*>(side.in_addr[size_t(slot)]),
                  chunks[size_t(side.next_chunk)].data(), kPairChunkBytes);
      if (slot == 0) {
        data.input_buffer_0_ptr = side.in_phys[0];
        data.input_buffer_0_packet_count = kPairChunkPackets;
        data.input_buffer_0_valid = 1;
      } else {
        data.input_buffer_1_ptr = side.in_phys[1];
        data.input_buffer_1_packet_count = kPairChunkPackets;
        data.input_buffer_1_valid = 1;
      }
      if (!had_valid && attached == 0) {
        data.input_buffer_read_offset = XMAContext::kBitsPerPacketHeader;
      }
      ++side.next_chunk;
      ++attached;
    }
  }
  data.Store(ctx_data);
  if (policy.kick && side.ctx->IsAllocated()) {
    side.ctx->Enable();
    (void)side.ctx->Work();
  }
  return drained;
}

void RunPair(PairSide& a, PairSide& b, rex::kernel::GuestAddressSpace* memory,
             const std::vector<std::vector<rex::u8>>& chunks, int ticks,
             const PairPolicy& pa = {}, const PairPolicy& pb = {}) {
  for (int i = 0; i < ticks; ++i) {
    PairTick(a, memory, chunks, pa);
    PairTick(b, memory, chunks, pb);
  }
}

}  // namespace

REX_TEST_CASE("Two XMA passthrough sides stay in step through interruptions",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const auto chunks = MakeMp3Chunks();
  const auto blocks = [](const PairSide& side) {
    return side.history.size() / XMAContext::kOutputBytesPerBlock;
  };
  const auto sound = [](const PairSide& side) {
    return std::any_of(side.history.begin(), side.history.end(), [](rex::u8 b) { return b != 0; });
  };
  auto check_pair = [&](const char* name, PairSide& left, PairSide& right, bool same = true) {
    INFO(name);
    CHECK(blocks(left) > 0);
    CHECK(blocks(right) > 0);
    CHECK(sound(left));
    CHECK(sound(right));
    CHECK(left.next_chunk == static_cast<int>(chunks.size()));
    CHECK(right.next_chunk == static_cast<int>(chunks.size()));
    CHECK(std::abs(int(blocks(left)) - int(blocks(right))) <= (same ? 0 : 18));
    if (same) {
      const size_t n = std::min(left.history.size(), right.history.size());
      size_t at = 0;
      while (at < n && left.history[at] == right.history[at]) ++at;
      CHECK(at == n);
    }
  };
  struct Pair {
    PairSide left, right;
  };
  auto fresh = [&] { return Pair{MakePairSide(memory, 0), MakePairSide(memory, 1)}; };

  {
    auto [left, right] = fresh();
    RunPair(left, right, memory, chunks, 200);
    check_pair("baseline", left, right);
    CHECK(blocks(left) >= 300);
  }
  {
    auto [left, right] = fresh();
    RunPair(left, right, memory, chunks, 10);
    PairPolicy paused;
    paused.mix = paused.refill = paused.kick = false;
    RunPair(left, right, memory, chunks, 20, paused, paused);
    RunPair(left, right, memory, chunks, 200);
    check_pair("pause", left, right);
  }
  {
    auto [left, right] = fresh();
    RunPair(left, right, memory, chunks, 10);
    for (int i = 0; i < 20; ++i) {
      std::thread kicker([&] {
        left.ctx->Enable();
        left.ctx->Work();
      });
      left.ctx->Disable();
      left.ctx->WaitIdle(false);
      kicker.join();
      PairTick(right, memory, chunks, {});
    }
    RunPair(left, right, memory, chunks, 200);
    check_pair("disable during a decode", left, right);
  }
  {
    auto [left, right] = fresh();
    RunPair(left, right, memory, chunks, 10);
    PairPolicy late;
    late.refill = false;
    RunPair(left, right, memory, chunks, 20, late, {});
    RunPair(left, right, memory, chunks, 200);
    check_pair("late refill one side", left, right);
  }
  {
    auto [left, right] = fresh();
    RunPair(left, right, memory, chunks, 10);
    PairPolicy full;
    full.mix = false;
    RunPair(left, right, memory, chunks, 20, full, {});
    RunPair(left, right, memory, chunks, 200);
    check_pair("output buffer full one side", left, right);
  }
  {
    auto [left, right] = fresh();
    std::vector<std::vector<rex::u8>> first(chunks.begin(), chunks.begin() + 2);
    RunPair(left, right, memory, first, 120);
    REQUIRE(left.next_chunk == 2);
    REQUIRE(right.next_chunk == 2);
    left.ctx->Clear();
    rex::kernel::XMA_CONTEXT_DATA out(memory->TranslateVirtual(left.ctx_addr));
    out.output_buffer_valid = 1;
    out.output_buffer_read_offset = 0;
    out.output_buffer_write_offset = 0;
    out.Store(memory->TranslateVirtual(left.ctx_addr));
    RunPair(left, right, memory, chunks, 200);
    check_pair("reset one side", left, right, false);
  }
}
