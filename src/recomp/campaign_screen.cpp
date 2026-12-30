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
#include <zlib.h>
#include "../render/vulkan_scene/scene.h"

#include <fstream>
#include <cstring>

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
    if (window) SDL_SetWindowMinimumSize(window, 640, 360);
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

// The disc's panorama is optional. Never delay setup or fail an import over decoration.
static SDL_Surface* ReadPanorama(const std::filesystem::path& data) {
  if (data.empty()) return nullptr;
  try {
    std::ifstream input(data / "interface/Artwork/lib_art (12).36t", std::ios::binary);
    constexpr size_t header = 4096, bytes = 1024 * 512 / 2;
    std::vector<std::uint8_t> raw(header + bytes);
    if (!input.read(reinterpret_cast<char*>(raw.data()), header)) return nullptr;
    const auto word = [&](size_t at) {
      return (std::uint32_t(raw[at]) << 24) | (raw[at + 1] << 16) |
             (raw[at + 2] << 8) | raw[at + 3];
    };
    const auto packed = word(4);
    if (word(0) != bytes || !packed || packed > bytes || word(32) != 4187135) return nullptr;
    std::vector<std::uint8_t> compressed(packed);
    if (!input.read(reinterpret_cast<char*>(compressed.data()), packed)) return nullptr;
    uLongf count = bytes;
    if (uncompress(raw.data() + header, &count, compressed.data(), packed) != Z_OK ||
        count != bytes) return nullptr;
    auto image = vk_scene::decode_texture(raw);
    if (image.width != 1024 || image.height != 512 || image.rgba.size() != 1024 * 512 * 4)
      return nullptr;
    auto* surface = SDL_CreateSurface(1024, 512, SDL_PIXELFORMAT_RGBA32);
    if (!surface) return nullptr;
    for (int row = 0; row < 512; ++row)
      std::memcpy(static_cast<std::uint8_t*>(surface->pixels) + row * surface->pitch,
                  image.rgba.data() + row * 4096, 4096);
    SDL_SetSurfaceBlendMode(surface, SDL_BLENDMODE_NONE);
    return surface;
  } catch (const std::exception&) {
    return nullptr;
  }
}

static void Backdrop(SDL_Surface& target, SDL_Surface* art, bool dialog) {
  SDL_FillSurfaceRect(&target, nullptr, SDL_MapSurfaceRGB(&target, 55, 39, 28));
  if (art) {
    const float scale = std::max(float(target.w) / art->w, float(target.h) / art->h);
    const int w = std::max(1, int(std::round(target.w / scale)));
    const int h = std::max(1, int(std::round(target.h / scale)));
    const SDL_Rect crop{(art->w - w) / 2, (art->h - h) / 2, w, h};
    SDL_BlitSurfaceScaled(art, &crop, &target, nullptr, SDL_SCALEMODE_LINEAR);
  }
  for (int y = 0; y < target.h; ++y) {
    const float t = std::clamp((float(y) / target.h - 0.38f) / 0.45f, 0.0f, 1.0f);
    const int light = int((dialog ? 45 : 250) * (1.0f - 0.96f * t * t * (3 - 2 * t)));
    auto* pixel = static_cast<std::uint8_t*>(target.pixels) + y * target.pitch;
    for (int x = 0; x < target.w; ++x, pixel += 4) {
      for (int c = 0; c < 3; ++c)
        pixel[c] = static_cast<std::uint8_t>((pixel[c] * light + (256 - light) * (12 - c * 2)) >> 8);
    }
  }
}

CampaignPainter::CampaignPainter(const std::filesystem::path& data)
    : previous_(ImGui::GetCurrentContext()), panorama_(ReadPanorama(data)) {
  auto* context = ImGui::CreateContext();
  context_ = context;
  ImGui::SetCurrentContext(context);
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
  // Use an installed book face where available, without shipping a system font.
  std::error_code ec;
#ifdef _WIN32
  const char* windows = SDL_getenv("SystemRoot");
  const auto fonts = std::filesystem::path(windows ? windows : "C:/Windows") / "Fonts";
  const std::filesystem::path faces[] = {fonts / "georgia.ttf", fonts / "times.ttf"};
#else
  const std::filesystem::path faces[] = {
      "/usr/share/fonts/truetype/liberation2/LiberationSerif-Regular.ttf",
      "/usr/share/fonts/liberation-serif/LiberationSerif-Regular.ttf",
      "/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf",
      "/usr/share/fonts/dejavu-serif-fonts/DejaVuSerif.ttf",
      "/usr/share/fonts/TTF/DejaVuSerif.ttf"};
#endif
  for (const auto& path : faces) {
    if (std::filesystem::is_regular_file(path, ec) &&
        io.Fonts->AddFontFromFileTTF(path.string().c_str(), 26.f)) return;
  }
  io.Fonts->AddFontDefault();
}

CampaignPainter::~CampaignPainter() {
  SDL_DestroySurface(panorama_);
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

  const float unit = std::min(high / 720.f, wide / 1120.f);
  const float letter = std::max(12.f, std::round(27.f * unit));
  const float title = std::max(16.f, std::round(46.f * unit));
  const float left = std::round(wide * 0.075f);
  const float width = wide - 2 * left;
  auto* draw = ImGui::GetBackgroundDrawList();
  auto* font = ImGui::GetFont();
  constexpr ImU32 ivory = IM_COL32(255, 245, 214, 255), gold = IM_COL32(245, 199, 110, 255);
  constexpr ImU32 dim = IM_COL32(220, 207, 187, 255);
  const auto failed = NoticeOf(picture.fault);
  const auto words = SceneNoticeWords(failed.value_or(SceneNotice::Preparing), language);
  auto hint = picture.asked_to_leave ? SceneNoticeHint::LeaveAgain : SceneNoticeHint::Leave;
  const auto label = [&](const char* text, float size, float x, float y, ImU32 color) {
    const ImVec2 pos{std::round(x), std::round(y)};
    draw->AddText(font, size, {pos.x + 1, pos.y + 2}, IM_COL32(0, 0, 0, 210), text, nullptr, width);
    draw->AddText(font, size, pos, color, text, nullptr, width);
  };
  const float y = failed ? high * .28f : high * .62f;
  const float heading = std::min(title, title * (width - 1) /
      std::max(1.f, font->CalcTextSizeA(title, FLT_MAX, 0, words.title).x));
  label(words.title, heading, left, y, ivory);
  label(words.body, letter, left, y + heading + 8 * unit, dim);
  if (!failed) {
    const float top = std::round(high * .835f);
    const float fill = width * std::clamp(picture.done, 0, kCampaignMaps) / kCampaignMaps;
    const float line = std::max(1.f, std::round(unit));
    const float bottom = top + 7 * line;
    draw->AddRectFilled({left - line, top - line}, {left + width + line, bottom + line},
                        IM_COL32(149, 111, 59, 255));
    draw->AddRectFilled({left, top}, {left + width, bottom}, IM_COL32(38, 26, 19, 255));
    draw->AddRectFilled({left, top}, {left + fill, bottom}, IM_COL32(199, 131, 49, 255));
    draw->AddRectFilled({left, top}, {left + fill, top + 3 * line}, gold);
    for (int i = 1; i < kCampaignMaps; ++i) {
      const float mark = std::round(left + width * i / kCampaignMaps);
      draw->AddRectFilled({mark, top}, {mark + line, bottom}, IM_COL32(43, 25, 10, 190));
    }
    const auto count = CampaignProgressText(picture.done, language);
    const float right = left + width - font->CalcTextSizeA(letter, width, 0, count.c_str()).x;
    label(count.c_str(), letter, right, high * .88f, gold);
  } else {
    hint = failed == SceneNotice::NotStarted ? SceneNoticeHint::Close : SceneNoticeHint::RetryOrLeave;
  }
  label(SceneNoticeHintText(hint, language), letter, left, high * .88f,
        picture.asked_to_leave ? gold : dim);
  ImGui::Render();
  Backdrop(target, panorama_, failed.has_value());
  Fill(target, *ImGui::GetDrawData());
}

CampaignScreenEnd ShowCampaignScreen(const CampaignSetup& setup, const CampaignScreen& screen) {
  Window window(screen.fullscreen);
  CampaignPainter painter(setup.data);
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
