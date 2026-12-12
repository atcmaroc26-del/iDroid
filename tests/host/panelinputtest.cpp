// SPDX-License-Identifier: GPL-3.0-or-later

#include "hostlink.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace idroid::hostlink;

namespace {

int failures = 0;

void check(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
  }
}

void word(std::vector<uint8_t>* out, uint32_t v) {
  for (int i = 0; i < 4; ++i) out->push_back(static_cast<uint8_t>(v >> (8 * i)));
}

void packet(std::vector<uint8_t>* out, uint32_t magic, std::array<uint32_t, 4> w) {
  word(out, magic);
  for (uint32_t v : w) word(out, v);
}

std::vector<uint8_t> wire() {
  std::vector<uint8_t> out;
  packet(&out, kTimeMagic, {0x55667788, 0x12345678, 0, 0});
  packet(&out, kTouchMagic, {2, 1, 0x3f000000, 0x3f800000});
  packet(&out, kTouchMagic, {3, 1, 0x3e800000, 0x3f400000});
  packet(&out, kNoPicturesMagic, {1, 0, 0, 0});
  std::vector<uint8_t> motion;
  word(&motion, kDeviceMotionMagic);
  for (uint32_t i = 0; i < 10; ++i) {
    float f = static_cast<float>(i) + 0.25f;
    uint32_t bits;
    std::memcpy(&bits, &f, 4);
    word(&motion, bits);
  }
  word(&motion, 0);
  out.insert(out.end(), motion.begin(), motion.end());
  packet(&out, kSensorMagic, {kGyro, 0x3f800000, 0x40000000, 0x40400000});
  packet(&out, kKeyMagic, {0x0c, 0x40, 1, 0});
  packet(&out, kWheelMagic, {0xbf800000, 0, 0, 0});
  // Larger than the 4 KiB internal buffer, with packets straddling its wrap point.
  for (int i = 0; i < 300; ++i)
    packet(&out, kTouchMagic, {4, 1, static_cast<uint32_t>(i), 0});
  return out;
}

void run_chunks(size_t chunk) {
  const std::vector<uint8_t> bytes = wire();
  InputStream stream;
  size_t at = 0;
  int touches = 0, wrapped = 0, motions = 0, sensors = 0, keys = 0, wheels = 0, controls = 0;
  bool host_shown = true;
  while (at < bytes.size()) {
    const size_t n = std::min({chunk, bytes.size() - at, stream.write_space()});
    check(n > 0, "a full stream always leaves room after decoding");
    if (n == 0) return;
    std::memcpy(stream.write_ptr(), bytes.data() + at, n);
    stream.wrote(n);
    at += n;
    for (;;) {
      Input in{};
      bool pictures_changed = false;
      const InputDecode d = stream.next(19, &in, &pictures_changed, &host_shown);
      if (d == InputDecode::kNeedMore) break;
      check(d != InputDecode::kInvalid, "valid wire packet decodes");
      if (d == InputDecode::kInvalid) return;
      if (d == InputDecode::kControl) {
        ++controls;
        continue;
      }
      check(in.source == 19, "input keeps its connection source");
      switch (in.kind) {
        case Input::kTouch:
          if (in.a == 4) {
            check(in.time_ns == 0x1234567855667788ull && in.b == 1, "wrapped touch keeps time and phase");
            const uint32_t want = static_cast<uint32_t>(wrapped);
            check(std::memcmp(&in.x, &want, 4) == 0, "wrapped touches stay ordered");
            ++wrapped;
          } else {
            check(in.time_ns == 0x1234567855667788ull, "touch inherits its historical timestamp");
            ++touches;
          }
          break;
        case Input::kDeviceMotion:
          ++motions;
          check(in.time_ns == 0x1234567855667788ull, "device motion inherits time");
          for (int i = 0; i < 10; ++i)
            check(std::fabs(in.motion[i] - (i + 0.25f)) < 1e-6f, "device-motion fields survive a split");
          break;
        case Input::kSensor:
          ++sensors;
          check(in.a == kGyro && in.x == 1 && in.y == 2 && in.z == 3, "sensor fields decode");
          break;
        case Input::kKey:
          ++keys;
          check(in.a == 0x000c0040 && in.b == 1, "consumer Home key decodes");
          break;
        case Input::kWheel:
          ++wheels;
          check(in.y == -1, "wheel decodes");
          break;
        default:
          check(false, "unexpected input kind");
      }
    }
  }
  check(touches == 2 && wrapped == 300 && motions == 1 && sensors == 1 && keys == 1 && wheels == 1,
        "every coalesced input arrives exactly once");
  check(controls == 2 && !host_shown, "TIME and NO_PICTURES controls apply without reaching the sink");
}

void invalid_magic_disconnects() {
  InputStream stream;
  const uint32_t bad = 0x12345678;
  std::memcpy(stream.write_ptr(), &bad, 4);
  stream.wrote(4);
  Input in{};
  bool changed = false, shown = true;
  check(stream.next(1, &in, &changed, &shown) == InputDecode::kInvalid, "unknown magic closes the stream");
  check(stream.write_space() == 4096, "invalid stream resets its storage");
}

}  // namespace

int main() {
  const std::vector<uint8_t> bytes = wire();
  for (size_t chunk = 1; chunk <= 97; ++chunk) run_chunks(chunk);
  run_chunks(bytes.size());
  invalid_magic_disconnects();
  if (failures) return 1;
  std::puts("panel input: coalesced, fragmented, 48-byte motion and wraparound streams pass");
  return 0;
}
