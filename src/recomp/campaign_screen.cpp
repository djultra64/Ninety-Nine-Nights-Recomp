#include "recomp/campaign_screen.h"

#include "recomp/scene_notice.h"

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_surface.h>
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_video.h>

#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace n3::recomp {
namespace {

// Everything the painter draws is an upright rectangle, with its corners in the
// first and third indices of each six. Glyphs are baked at the size drawn.
void Fill(SDL_Surface& target, const ImDrawData& data) {
  for (ImTextureData* texture : *data.Textures) {
    if (texture->Status == ImTextureStatus_WantDestroy) {
      texture->SetStatus(ImTextureStatus_Destroyed);
    } else if (texture->Status != ImTextureStatus_OK) {
      texture->SetTexID(1);
      texture->SetStatus(ImTextureStatus_OK);
    }
  }
  for (const ImDrawList* list : data.CmdLists) {
    for (const ImDrawCmd& command : list->CmdBuffer) {
      const ImTextureData* const atlas = command.TexRef._TexData;
      if (!atlas || !atlas->Pixels) continue;
      const ImDrawVert* const vertices = list->VtxBuffer.Data + command.VtxOffset;
      const ImDrawIdx* index = list->IdxBuffer.Data + command.IdxOffset;
      for (const ImDrawIdx* const end = index + command.ElemCount; index + 6 <= end; index += 6) {
        const ImDrawVert& first = vertices[index[0]];
        const ImDrawVert& last = vertices[index[2]];
        const float wide = last.pos.x - first.pos.x, high = last.pos.y - first.pos.y;
        const ImVec4 color = ImGui::ColorConvertU32ToFloat4(first.col);
        const float rgb[3] = {color.x * 255, color.y * 255, color.z * 255};
        const int left = std::max(0, static_cast<int>(std::lround(first.pos.x)));
        const int right = std::min(target.w, static_cast<int>(std::lround(last.pos.x)));
        const int bottom = std::min(target.h, static_cast<int>(std::lround(last.pos.y)));
        for (int y = std::max(0, static_cast<int>(std::lround(first.pos.y))); y < bottom; ++y) {
          const float down = (static_cast<float>(y) + 0.5f - first.pos.y) / high;
          const int row = std::clamp(static_cast<int>((first.uv.y + (last.uv.y - first.uv.y) * down) *
                                                      static_cast<float>(atlas->Height)),
                                     0, atlas->Height - 1);
          auto* out = static_cast<std::uint8_t*>(target.pixels) + y * target.pitch + left * 4;
          for (int x = left; x < right; ++x, out += 4) {
            const float along = (static_cast<float>(x) + 0.5f - first.pos.x) / wide;
            const int column = std::clamp(
                static_cast<int>((first.uv.x + (last.uv.x - first.uv.x) * along) *
                                 static_cast<float>(atlas->Width)),
                0, atlas->Width - 1);
            // The alpha is the last byte of the texel, or its only one.
            const std::uint8_t* const texel =
                atlas->Pixels + (row * atlas->Width + column + 1) * atlas->BytesPerPixel - 1;
            const float cover = color.w * static_cast<float>(*texel) / 255;
            for (int channel = 0; channel < 3; ++channel) {
              const float under = out[channel];
              out[channel] = static_cast<std::uint8_t>(under + (rgb[channel] - under) * cover + 0.5f);
            }
          }
        }
      }
    }
  }
}

// A preparation in its own thread, so that the window keeps answering.
class Worker {
 public:
  Worker(const CampaignSetup& setup, const std::function<void(std::string_view)>& log)
      : thread_([this, &setup, &log] {
          fault_ = PrepareCampaign(
              setup, {RunSdlProcess, [this](int done) { done_ = done; },
                      [this] { return stopping_.load(); }, log});
          finished_ = true;
        }) {}
  ~Worker() {
    stopping_ = true;
    thread_.join();
  }
  bool Finished() const { return finished_; }
  CampaignFault Fault() const { return finished_ ? fault_.load() : CampaignFault::None; }
  int Done() const { return done_; }

 private:
  std::atomic<int> done_{0};
  std::atomic<CampaignFault> fault_{CampaignFault::None};
  std::atomic<bool> finished_{false}, stopping_{false};
  std::thread thread_;  // Last: it uses the rest.
};

struct Window {
  bool video = false, pads = false;
  SDL_Window* window = nullptr;
  SDL_Surface* page = nullptr;
  std::vector<SDL_Gamepad*> open;

  explicit Window(bool fullscreen) {
    // SDL's Wayland driver only takes pictures from a renderer. The desktops and
    // gamescope run X11 programs too, and this ends before the game chooses.
    const char* const hint = SDL_GetHint(SDL_HINT_VIDEO_DRIVER);
    const std::string preferred = hint ? hint : "";
    SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "x11,windows", SDL_HINT_OVERRIDE);
    video = SDL_InitSubSystem(SDL_INIT_VIDEO);
    // A reset alone would also forget the order the program chose for the game.
    SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
    if (!preferred.empty())
      SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, preferred.c_str(), SDL_HINT_DEFAULT);
    if (!video) return;
    pads = SDL_InitSubSystem(SDL_INIT_GAMEPAD);
    SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (fullscreen) flags |= SDL_WINDOW_FULLSCREEN;
    window = SDL_CreateWindow("Ninety-Nine Nights", 1280, 720, flags);
  }
  ~Window() {
    for (auto* pad : open) SDL_CloseGamepad(pad);
    SDL_DestroySurface(page);
    SDL_DestroyWindow(window);
    if (pads) SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    if (video) SDL_QuitSubSystem(SDL_INIT_VIDEO);
  }
  Window(const Window&) = delete;
  Window& operator=(const Window&) = delete;

  bool Show(CampaignPainter& painter, const CampaignPicture& picture, settings::Language language) {
    SDL_Surface* const shown = window ? SDL_GetWindowSurface(window) : nullptr;
    if (!shown) return false;
    if (!page || page->w != shown->w || page->h != shown->h) {
      SDL_DestroySurface(page);
      page = SDL_CreateSurface(shown->w, shown->h, SDL_PIXELFORMAT_RGBA32);
      if (!page) return false;
    }
    painter.Paint(*page, picture, language);
    return SDL_BlitSurface(page, nullptr, shown, nullptr) && SDL_UpdateWindowSurface(window);
  }
};

enum class Press { None, Accept, Back, Close };
Press Read(const SDL_Event& event, std::vector<SDL_Gamepad*>& pads) {
  switch (event.type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
      return Press::Close;
    case SDL_EVENT_GAMEPAD_ADDED:
      if (auto* pad = SDL_OpenGamepad(event.gdevice.which)) pads.push_back(pad);
      return Press::None;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
      if (event.gbutton.button == SDL_GAMEPAD_BUTTON_EAST) return Press::Back;
      if (event.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH ||
          event.gbutton.button == SDL_GAMEPAD_BUTTON_START)
        return Press::Accept;
      return Press::None;
    case SDL_EVENT_KEY_DOWN:
      if (event.key.repeat) return Press::None;
      if (event.key.key == SDLK_ESCAPE) return Press::Back;
      if (event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER ||
          event.key.key == SDLK_SPACE)
        return Press::Accept;
      return Press::None;
    default:
      return Press::None;
  }
}

}  // namespace

CampaignPainter::CampaignPainter() : previous_(ImGui::GetCurrentContext()) {
  auto* context = ImGui::CreateContext();
  context_ = context;
  ImGui::SetCurrentContext(context);
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
  io.Fonts->AddFontDefault();
}

CampaignPainter::~CampaignPainter() {
  ImGui::SetCurrentContext(static_cast<ImGuiContext*>(context_));
  for (ImTextureData* texture : ImGui::GetPlatformIO().Textures) {
    texture->SetTexID(ImTextureID_Invalid);
    texture->SetStatus(ImTextureStatus_Destroyed);
  }
  ImGui::DestroyContext(static_cast<ImGuiContext*>(context_));
  ImGui::SetCurrentContext(static_cast<ImGuiContext*>(previous_));
}

void CampaignPainter::Paint(SDL_Surface& target, const CampaignPicture& picture,
                            settings::Language language) {
  const float wide = static_cast<float>(target.w), high = static_cast<float>(target.h);
  ImGui::SetCurrentContext(static_cast<ImGuiContext*>(context_));
  ImGui::GetIO().DisplaySize = {wide, high};
  ImGui::NewFrame();

  // For a sofa as much as for a desk. The font is made of squares 1/13 high, and
  // is sharp only when each takes whole pixels.
  constexpr float kSquares = 13.0f;
  const float square = std::max(1.0f, std::round(std::min(high / 26.0f, wide / 42.0f) / kSquares));
  const float letter = square * kSquares;
  const float width = std::min(wide * 0.8f, letter * 34.0f);
  const float left = std::round((wide - width) / 2);
  float y = high * 0.24f;
  auto* const draw = ImGui::GetBackgroundDrawList();
  auto* const font = ImGui::GetFont();
  const auto write = [&](const char* text, float size, ImU32 color, bool centered = false) {
    const ImVec2 area = font->CalcTextSizeA(size, width, width, text);
    y = std::round(y);
    draw->AddText(font, size, {centered ? std::round(left + (width - area.x) / 2) : left, y}, color, text,
                  nullptr, width);
    y += area.y;
  };
  constexpr ImU32 kText = IM_COL32(235, 235, 235, 255), kDim = IM_COL32(170, 170, 170, 255);
  constexpr ImU32 kBar = IM_COL32(196, 160, 88, 255), kGroove = IM_COL32(60, 60, 60, 255);
  const auto failed = NoticeOf(picture.fault);
  const auto words = SceneNoticeWords(failed.value_or(SceneNotice::Preparing), language);
  write(words.title, letter + 2 * kSquares * std::ceil(square / 4), kText);
  y += letter;
  write(words.body, letter, kText);
  y += letter * 1.5f;
  auto hint = picture.asked_to_leave ? SceneNoticeHint::LeaveAgain : SceneNoticeHint::Leave;
  if (!failed) {
    const float full = static_cast<float>(picture.done) / kCampaignMaps;
    draw->AddRectFilled({left, y}, {left + width, y + letter}, kGroove);
    draw->AddRectFilled({left, y}, {left + width * full, y + letter}, kBar);
    y += letter * 1.5f;
    write(CampaignProgressText(picture.done, language).c_str(), letter, kText, true);
  } else {
    hint = failed == SceneNotice::NotStarted ? SceneNoticeHint::Close
                                             : SceneNoticeHint::RetryOrLeave;
  }
  y = std::max(y + letter, high * 0.82f);
  write(SceneNoticeHintText(hint, language), letter, picture.asked_to_leave ? kText : kDim, true);

  ImGui::Render();
  SDL_FillSurfaceRect(&target, nullptr, SDL_MapSurfaceRGB(&target, 12, 12, 14));
  Fill(target, *ImGui::GetDrawData());
}

CampaignScreenEnd ShowCampaignScreen(const CampaignSetup& setup, const CampaignScreen& screen) {
  Window window(screen.fullscreen);
  CampaignPainter painter;
  CampaignPicture shown;
  if (!window.Show(painter, shown, screen.language)) {
    screen.log(std::string("N3 campaign preparation has no window: ") + SDL_GetError());
    return CampaignScreenEnd::NoWindow;
  }
  auto worker = std::make_unique<Worker>(setup, screen.log);
  LeaveConfirmation leave;
  const Uint64 start = SDL_GetTicks();
  for (;;) {
    if (screen.closing()) return CampaignScreenEnd::Left;
    const bool finished = worker->Finished();
    const auto fault = worker->Fault();
    if (finished && fault == CampaignFault::None) return CampaignScreenEnd::Ready;

    SDL_Event event;
    bool damaged = false;
    const bool any = SDL_WaitEventTimeout(&event, 100);
    const double seconds = static_cast<double>(SDL_GetTicks() - start) / 1000;
    for (bool some = any; some; some = SDL_PollEvent(&event)) {
      damaged |= event.type == SDL_EVENT_WINDOW_EXPOSED ||
                 event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
      const auto press = Read(event, window.open);
      if (press == Press::Close) return CampaignScreenEnd::Left;
      if (press == Press::None) continue;
      if (finished) {
        // Nothing that a second attempt could mend.
        if (press == Press::Back || fault == CampaignFault::Preparer) return CampaignScreenEnd::Left;
        worker.reset();
        worker = std::make_unique<Worker>(setup, screen.log);
        leave = {};
        break;
      }
      if (press == Press::Back && leave.Press(seconds)) return CampaignScreenEnd::Left;
    }
    const CampaignPicture picture{worker->Done(), worker->Fault(), leave.Asking(seconds)};
    if (picture == shown && !damaged) continue;
    shown = picture;
    window.Show(painter, shown, screen.language);
  }
}

}  // namespace n3::recomp
