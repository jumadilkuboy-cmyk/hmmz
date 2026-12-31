// ChunkSched 0.8.0 - menu in-game (C++17)
#include "overlay.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/input.h>
#include <dlfcn.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cfloat>
#include <cstdio>
#include <mutex>

#include "dobby.h"
#include "imgui.h"
#include "imgui_impl_android.h"
#include "imgui_impl_opengl3.h"

namespace {

using SwapFn = EGLBoolean (*)(EGLDisplay, EGLSurface);
using GetEventFn = int32_t (*)(AInputQueue *, AInputEvent **);

// ABI pl/legacy/LegacyInput.h dari preloader LeviLauncher
using TouchFn = bool (*)(int action, int pointerId, float x, float y);
struct PreloaderInput {
  void (*RegisterTouchCallback)(TouchFn);
};

struct Rect {
  float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
  bool has(float x, float y) const { return x >= x0 && x < x1 && y >= y0 && y < y1; }
};

SwapFn orig_swap;
GetEventFn orig_get_event;
void *swap_target, *event_target;
bool swap_hooked, event_hooked;
std::atomic<bool> active{false}, preloader_seen{false};
std::atomic<int> in_flight{0};

// ImGui tidak thread-safe: semua di bawah ini dijaga ui_mu (render vs input)
std::mutex ui_mu;
ImGuiContext *imgui;
EGLContext egl_ctx = EGL_NO_CONTEXT;
int context_inits;
float scale = 1.0f;
double last_frame;
Rect pill_rect, menu_rect;
ImVec2 pill_pos(16.0f, 16.0f);
bool menu_open, pill_dragged, editing, captured;
int captured_id;
CsSettings edit;

void logf(const char *what, const char *detail) {
  char b[256];
  snprintf(b, sizeof b, "overlay: %s%s%s", what, detail ? ": " : "", detail ? detail : "");
  cs_log(b);
}

double mono() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}

/* ---------- UI ---------- */

void draw_pill() {
  const ImGuiIO &io = ImGui::GetIO();
  ImGui::SetNextWindowPos(pill_pos);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::Begin("##cs_pill", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                   ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                   ImGuiWindowFlags_NoMove);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 100.0f * scale);
  const bool clicked = ImGui::Button("CS", ImVec2(52 * scale, 30 * scale));
  if (ImGui::IsItemActivated()) pill_dragged = false;
  if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) pill_dragged = true;
  if (ImGui::IsItemActive() && pill_dragged) {
    pill_pos.x += io.MouseDelta.x;
    pill_pos.y += io.MouseDelta.y;
  }
  if (clicked && !pill_dragged) menu_open = !menu_open;
  const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
  pill_rect = {a.x, a.y, b.x, b.y};
  ImGui::PopStyleVar();
  ImGui::End();
  ImGui::PopStyleVar(2);

  const float max_x = io.DisplaySize.x - 52 * scale, max_y = io.DisplaySize.y - 30 * scale;
  pill_pos.x = pill_pos.x < 0 ? 0 : pill_pos.x > max_x ? max_x : pill_pos.x;
  pill_pos.y = pill_pos.y < 0 ? 0 : pill_pos.y > max_y ? max_y : pill_pos.y;
}

void slider(const char *label, int key, int min, int max, bool &commit, bool &busy) {
  ImGui::SliderInt(label, &edit.v[key], min, max);
  busy |= ImGui::IsItemActive();
  commit |= ImGui::IsItemDeactivatedAfterEdit();
}

void draw_menu() {
  const ImGuiIO &io = ImGui::GetIO();
  CsSettings set;
  CsStatus st;
  cs_snapshot(&set, &st);
  if (!editing) edit = set;  // saat slider ditahan, jangan ditimpa

  ImGui::SetNextWindowPos(ImVec2(80 * scale, 8 * scale), ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSizeConstraints(ImVec2(330 * scale, 0),
                                      ImVec2(330 * scale, io.DisplaySize.y - 16 * scale));
  ImGui::Begin("ChunkSched 0.8.0", &menu_open,
               ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse |
                   ImGuiWindowFlags_NoSavedSettings);

  if (!st.ready) {
    ImGui::TextUnformatted("Memuat...");
  } else {
    const char *state = st.fallback ? "FALLBACK"
                        : set.mode == CS_MODE_LOG ? "LOG"
                        : st.engaged ? "AKTIF" : "siaga";
    const ImVec4 color = st.fallback ? ImVec4(1.0f, 0.4f, 0.4f, 1.0f)
                         : st.engaged ? ImVec4(0.4f, 1.0f, 0.5f, 1.0f)
                                      : ImVec4(0.8f, 0.8f, 0.8f, 1.0f);
    ImGui::TextColored(color, "%s", state);
    ImGui::SameLine();
    ImGui::Text("| CPU %.0f%% | diturunkan: %d", st.load, st.lowered);
    ImGui::Separator();

    static const char *const NAME[CS_NPRESET] = {"Balanced", "Elytra", "Shader", "Hemat"};
    bool commit = false, busy = false;
    const int match = cs_preset_match(&edit);
    const float width = (ImGui::GetContentRegionAvail().x -
                         ImGui::GetStyle().ItemSpacing.x * (CS_NPRESET - 1)) / CS_NPRESET;
    for (int i = 0; i < CS_NPRESET; i++) {
      if (i) ImGui::SameLine();
      const bool on = match == i;
      if (on) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.15f, 0.55f, 0.3f, 1.0f));
      if (ImGui::Button(NAME[i], ImVec2(width, 0))) {
        cs_preset_fill(&edit, i);
        commit = true;
      }
      if (on) ImGui::PopStyleColor();
    }
    if (match < 0) ImGui::TextDisabled("Custom (dasar: %s)", NAME[edit.preset]);
    ImGui::Separator();

    if (ImGui::RadioButton("Adaptive", edit.mode == CS_MODE_ADAPTIVE)) edit.mode = CS_MODE_ADAPTIVE, commit = true;
    ImGui::SameLine();
    if (ImGui::RadioButton("Apply", edit.mode == CS_MODE_APPLY)) edit.mode = CS_MODE_APPLY, commit = true;
    ImGui::SameLine();
    if (ImGui::RadioButton("Log", edit.mode == CS_MODE_LOG)) edit.mode = CS_MODE_LOG, commit = true;

    ImGui::PushItemWidth(-90 * scale);
    slider("Nice", CS_NICE, 2, 9, commit, busy);
    slider("Spike %", CS_SPIKE, 0, 60, commit, busy);
    slider("Hold (ms)", CS_HOLD, 1000, 10000, commit, busy);
    ImGui::PopItemWidth();

    bool protect = edit.v[CS_IO] != 0;
    if (ImGui::Checkbox("Protect I/O", &protect)) {
      edit.v[CS_IO] = protect;
      commit = true;
    }
    editing = busy;
    if (commit) cs_submit(&edit);  // worker yang menerapkan dan menulis file
  }

  const ImVec2 p = ImGui::GetWindowPos(), s = ImGui::GetWindowSize();
  menu_rect = {p.x, p.y, p.x + s.x, p.y + s.y};
  ImGui::End();
}

/* ---------- render ---------- */

bool init_imgui(int height) {
  // Context lama sengaja ditinggalkan: objek GL-nya milik EGL context yang sudah hilang,
  // glDelete di context baru bisa menghapus objek milik game.
  if (context_inits >= 8) return false;
  context_inits++;
  IMGUI_CHECKVERSION();
  imgui = ImGui::CreateContext();
  ImGui::SetCurrentContext(imgui);
  scale = height / 400.0f;
  scale = scale < 1.0f ? 1.0f : scale > 3.5f ? 3.5f : scale;

  ImGuiIO &io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.LogFilename = nullptr;
  io.MouseDragThreshold = 8.0f * scale;
  ImFontConfig font;
  font.SizePixels = 13.0f * scale;
  io.Fonts->AddFontDefault(&font);

  ImGui::StyleColorsDark();
  ImGuiStyle &style = ImGui::GetStyle();
  style.WindowRounding = 8;
  style.FrameRounding = 4;
  style.FramePadding = ImVec2(6, 5);
  style.GrabMinSize = 18;
  style.ScaleAllSizes(scale);
  style.TouchExtraPadding = ImVec2(3 * scale, 3 * scale);

  // window nullptr: ImGui_ImplAndroid_NewFrame tidak dipakai, ukuran diambil dari EGL
  ImGui_ImplAndroid_Init(nullptr);
  if (!ImGui_ImplOpenGL3_Init("#version 300 es")) {
    logf("ImGui_ImplOpenGL3_Init gagal", nullptr);
    imgui = nullptr;
    return false;
  }
  logf("menu siap", nullptr);
  return true;
}

void render(EGLDisplay dpy, EGLSurface surface) {
  const EGLContext ctx = eglGetCurrentContext();
  EGLint w = 0, h = 0;
  if (ctx == EGL_NO_CONTEXT || !eglQuerySurface(dpy, surface, EGL_WIDTH, &w) ||
      !eglQuerySurface(dpy, surface, EGL_HEIGHT, &h) || w < 320 || h < 240)
    return;

  std::lock_guard<std::mutex> lock(ui_mu);
  if (ctx != egl_ctx) {
    egl_ctx = ctx;
    editing = false;
    if (!init_imgui(h)) imgui = nullptr;
  }
  if (!imgui) return;
  ImGui::SetCurrentContext(imgui);

  ImGuiIO &io = ImGui::GetIO();
  io.DisplaySize = ImVec2(static_cast<float>(w), static_cast<float>(h));
  const double now = mono();
  io.DeltaTime = last_frame > 0 && now > last_frame ? static_cast<float>(now - last_frame) : 1.0f / 60;
  last_frame = now;

  // state yang tidak (selalu) dipulihkan backend ImGui
  GLint fbo = 0, pbo = 0;
  GLboolean mask[4];
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fbo);
  glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &pbo);
  glGetBooleanv(GL_COLOR_WRITEMASK, mask);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

  ImGui_ImplOpenGL3_NewFrame();
  ImGui::NewFrame();
  draw_pill();
  if (menu_open) draw_menu();
  else editing = false;
  ImGui::Render();
  ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

  glColorMask(mask[0], mask[1], mask[2], mask[3]);
  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(pbo));
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(fbo));
}

EGLBoolean hook_swap(EGLDisplay dpy, EGLSurface surface) {
  in_flight++;
  if (active) render(dpy, surface);
  const EGLBoolean r = orig_swap(dpy, surface);
  in_flight--;
  return r;
}

/* ---------- sentuhan ---------- */

// ui_mu harus sudah dikunci
bool over_ui(float x, float y) { return pill_rect.has(x, y) || (menu_open && menu_rect.has(x, y)); }

void release_touch(ImGuiIO &io, bool cancel) {
  if (cancel) io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);  // jangan dihitung klik
  io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
  io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
}

// Jalur utama (LeviLauncher). true = game tidak menerima event ini.
// Hanya gerakan yang DIMULAI oleh jari pertama di atas menu yang diambil.
bool on_touch(int action, int id, float x, float y) {
  preloader_seen = true;
  if (!active) return false;
  std::lock_guard<std::mutex> lock(ui_mu);
  if (!imgui) return false;
  if (action == AMOTION_EVENT_ACTION_DOWN) {
    captured = over_ui(x, y);
    captured_id = id;
  }
  if (!captured) return false;

  ImGui::SetCurrentContext(imgui);
  ImGuiIO &io = ImGui::GetIO();
  io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
  if (action == AMOTION_EVENT_ACTION_CANCEL) {
    release_touch(io, true);
    captured = false;
    return true;
  }
  if (id == captured_id) {
    if (action == AMOTION_EVENT_ACTION_DOWN) {
      io.AddMousePosEvent(x, y);
      io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    } else if (action == AMOTION_EVENT_ACTION_MOVE) {
      io.AddMousePosEvent(x, y);
    } else if (action == AMOTION_EVENT_ACTION_UP || action == AMOTION_EVENT_ACTION_POINTER_UP) {
      io.AddMousePosEvent(x, y);
      release_touch(io, false);
    }
  }
  if (action == AMOTION_EVENT_ACTION_UP) captured = false;
  return true;
}

// Jalur cadangan untuk game/loader yang membaca input lewat AInputQueue
bool consume_native(const AInputEvent *ev) {
  if (!active || preloader_seen || AInputEvent_getType(ev) != AINPUT_EVENT_TYPE_MOTION ||
      (AInputEvent_getSource(ev) & AINPUT_SOURCE_TOUCHSCREEN) != AINPUT_SOURCE_TOUCHSCREEN)
    return false;
  const int action = AMotionEvent_getAction(ev) & AMOTION_EVENT_ACTION_MASK;
  std::lock_guard<std::mutex> lock(ui_mu);
  if (!imgui) return false;
  if (action == AMOTION_EVENT_ACTION_DOWN)
    captured = over_ui(AMotionEvent_getX(ev, 0), AMotionEvent_getY(ev, 0));
  if (!captured) return false;

  ImGui::SetCurrentContext(imgui);
  if (action == AMOTION_EVENT_ACTION_DOWN || action == AMOTION_EVENT_ACTION_MOVE ||
      action == AMOTION_EVENT_ACTION_UP)
    ImGui_ImplAndroid_HandleInputEvent(const_cast<AInputEvent *>(ev));
  else if (action == AMOTION_EVENT_ACTION_CANCEL)
    release_touch(ImGui::GetIO(), true);
  if (action == AMOTION_EVENT_ACTION_UP || action == AMOTION_EVENT_ACTION_CANCEL) captured = false;
  return true;
}

int32_t hook_get_event(AInputQueue *queue, AInputEvent **out) {
  in_flight++;
  int32_t r;
  for (;;) {
    r = orig_get_event(queue, out);
    if (r < 0 || !out || !*out || !consume_native(*out)) break;
    AInputQueue_finishEvent(queue, *out, 1);
  }
  in_flight--;
  return r;
}

/* ---------- pasang / lepas ---------- */

void *symbol(const char *lib, const char *name) {
  void *h = dlopen(lib, RTLD_NOW);
  return h ? dlsym(h, name) : nullptr;
}

// menyesuaikan dua bentuk tanda tangan DobbyHook (void* lama, dobby_dummy_func_t baru)
template <class R, class O>
int hook_with(int (*fn)(void *, R, O), void *target, void *replacement, void **original) {
  return fn(target, reinterpret_cast<R>(replacement), reinterpret_cast<O>(original));
}

bool install(void *target, void *replacement, void **original) {
  return target && hook_with(DobbyHook, target, replacement, original) == 0;
}

// Preloader tidak punya "unregister" callback, jadi .so tidak boleh sampai di-unmap
void pin_library() {
  Dl_info info;
  if (!dladdr(reinterpret_cast<void *>(&on_touch), &info) || !info.dli_fname ||
      !dlopen(info.dli_fname, RTLD_NOW | RTLD_NODELETE))
    logf("library tidak bisa dipin", dlerror());
}

void register_preloader_touch() {
  static bool done;
  if (done) return;
  using GetFn = PreloaderInput *(*)();
  auto get = reinterpret_cast<GetFn>(dlsym(RTLD_DEFAULT, "GetPreloaderInput"));
  if (!get) get = reinterpret_cast<GetFn>(symbol("libpreloader.so", "GetPreloaderInput"));
  PreloaderInput *input = get ? get() : nullptr;
  if (!input || !input->RegisterTouchCallback) {
    logf("API sentuh preloader tidak ada, hanya AInputQueue", nullptr);
    return;
  }
  pin_library();
  input->RegisterTouchCallback(on_touch);
  done = true;
  logf("sentuhan lewat API preloader", nullptr);
}

}  // namespace

extern "C" int overlay_start(void) {
  if (active) return 1;
  swap_target = symbol("libEGL.so", "eglSwapBuffers");
  swap_hooked = install(swap_target, reinterpret_cast<void *>(hook_swap),
                        reinterpret_cast<void **>(&orig_swap));
  if (!swap_hooked) {
    logf("hook eglSwapBuffers gagal", nullptr);
    return 0;
  }
  event_target = symbol("libandroid.so", "AInputQueue_getEvent");
  event_hooked = install(event_target, reinterpret_cast<void *>(hook_get_event),
                         reinterpret_cast<void **>(&orig_get_event));
  if (!event_hooked) logf("hook AInputQueue_getEvent gagal", nullptr);
  register_preloader_touch();
  active = true;
  return 1;
}

extern "C" void overlay_stop(void) {
  active = false;
  if (swap_hooked) DobbyDestroy(swap_target);
  if (event_hooked) DobbyDestroy(event_target);
  swap_hooked = event_hooked = false;
  for (int i = 0; i < 100 && in_flight > 0; i++) usleep(10000);  // tunggu hook yang sedang jalan
  std::lock_guard<std::mutex> lock(ui_mu);
  captured = menu_open = editing = false;
}
