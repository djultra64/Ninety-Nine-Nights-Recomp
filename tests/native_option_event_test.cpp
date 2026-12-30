#include "recomp/native_option_event.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

int main() {
  using namespace n3::recomp;
  assert(DecodeResolutionEvent(0x03901008, 8) == ResolutionDirection::Previous);
  assert(DecodeResolutionEvent(0x03901008, 9) == ResolutionDirection::Next);
  for (unsigned id = 0x03901001; id <= 0x03901007; ++id) {
    assert(!DecodeResolutionEvent(id, 8));
    assert(!DecodeResolutionEvent(id, 9));
  }
  for (unsigned kind : {0u, 1u, 6u, 7u, 10u, 0xffffffffu}) {
    assert(!DecodeResolutionEvent(0x03901008, kind));
  }
  assert(!DecodeResolutionEvent(0, 8));
  assert(!DecodeResolutionEvent(0x03901009, 9));
  assert(!DecodeResolutionEvent(0x0390100a, 9));

  // Language on the first page and the six rows of the Video page.
  const struct { unsigned control; VideoRow row; } rows[]{
      {0x03901008, VideoRow::Resolution},
      {0x03901009, VideoRow::AntiAliasing},
      {0x0390100a, VideoRow::DisplayMode},
      {0x0390100b, VideoRow::Language},
      {0x0390100d, VideoRow::VSync},
      {0x0390100e, VideoRow::Anisotropic},
      {0x0390100f, VideoRow::DrawDistance}};
  for (const auto& button : rows) {
    const auto left = DecodeVideoEvent(button.control, 8);
    assert(left && left->row == button.row && left->direction == ResolutionDirection::Previous);
    const auto right = DecodeVideoEvent(button.control, 9);
    assert(right && right->row == button.row && right->direction == ResolutionDirection::Next);
    for (unsigned kind : {0u, 1u, 6u, 7u, 10u, 0xffffffffu}) {
      assert(!DecodeVideoEvent(button.control, kind));
    }
  }
  for (unsigned id = 0x03901001; id <= 0x03901007; ++id) {
    assert(!DecodeVideoEvent(id, 8));
    assert(!DecodeVideoEvent(id, 9));
  }
  assert(!DecodeVideoEvent(0, 8));
  // The Video entry is navigation, not a row with a value.
  assert(!VideoRowOf(0x0390100c));
  assert(!DecodeVideoEvent(0x0390100c, 9));
  assert(!VideoRowOf(0x03901010));
  assert(!DecodeVideoEvent(0x03901010, 8));
  assert(!DecodeVideoEvent(0x03901010, 9));
  assert(!DecodeVideoEvent(0x03901011, 9));
}
