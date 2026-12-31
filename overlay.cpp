// ChunkSched 0.8.0 - menu in-game (C++17)
#include "overlay.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/input.h>
#include <dlfcn.h>
#include <time.h>
#include <unistd.h>

#include <pthread.h>

#include <atomic>
#include <cerrno>
#include <cfloat>
#include <cstdint>
#include <cstdio>
#include <cstring>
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
std::atomic<bool> swap_hooked{false}, event_hooked{false};
std::atomic<bool> swap_bad{false}, event_bad{false};  // loop trampoline pernah terdeteksi: jangan dipasang lagi
std::atomic<bool> active{false}, preloader_seen{false};
std::atomic<int> in_flight{0};

// Penjaga re-entrancy per thread, dipakai SEMUA hook.
// in_hook : true selama thread ini ada di dalam salah satu hook kita; hanya hook terluar
//           yang boleh menggambar UI / mengonsumsi input, panggilan nested langsung ke orig_*.
// *_nest  : counter pelengkap. bool saja tidak bisa memutus loop trampoline (nested tetap
//           memanggil orig_*, yang berputar balik ke hook, sampai stack habis).
constexpr int MAX_NEST = 3;  // 1 = hook luar, 2..3 = nested sah (hook mod lain), 4 = loop
static thread_local bool in_hook = false;
static thread_local int swap_nest = 0;
static thread_local int event_nest = 0;
static thread_local bool in_ui = false;  // thread ini sedang memegang ui_mu (di dalam render)

struct HookScope {
  int &depth;
  const bool outer;
  explicit HookScope(int &d) : depth(d), outer(!in_hook) {
    depth++;
    in_hook = true;
    in_flight++;
  }
  ~HookScope() {
    in_flight--;
    depth--;
    if (outer) in_hook = false;
  }
};

// Pemasangan hook tertunda (thread latar)
std::mutex life_mu;
pthread_t installer_thr;
bool installer_alive;  // dijaga life_mu
std::atomic<bool> installer_done{false}, stop_req{false}, swap_seen{false};

// ImGui tidak thread-safe: semua di bawah ini dijaga ui_mu (render vs input)
std::mutex ui_mu;
ImGuiContext *imgui;
EGLContext egl_ctx = EGL_NO_CONTEXT;
int context_inits;
bool first_frame_logged;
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

/* ---------- frametime (uji A/B) ---------- */
// Hanya disentuh thread render, di bawah ui_mu.

constexpr int BINS = 1000;        // 0,25 ms per bin, sampai 250 ms
constexpr double BIN_MS = 0.25;
constexpr double SKIP_S = 3.0;    // jeda setelah menu ditutup atau scheduler di-on/off

struct FrameStats {
  uint32_t hist[BINS];
  uint32_t n, engaged;
  double sum_ms;

  void add(double ms, bool act) {
    int i = static_cast<int>(ms / BIN_MS);
    hist[i < BINS ? i : BINS - 1]++;
    n++;
    engaged += act;
    sum_ms += ms;
  }
  double percentile(int pct) const {
    const uint64_t target = (static_cast<uint64_t>(n) * pct + 99) / 100;
    uint64_t seen = 0;
    for (int i = 0; i < BINS; i++) {
      seen += hist[i];
      if (seen >= target) return (i + 1) * BIN_MS;
    }
    return BINS * BIN_MS;
  }
};

FrameStats stats[2];  // [0] = scheduler OFF, [1] = ON
double skip_until, next_poll;
bool sched_on, sched_engaged, menu_was_open;
decltype(CsSettings::mode) on_mode = CS_MODE_ADAPTIVE;  // mode yang dipulihkan saat tombol ON ditekan

void record_frame(double now, double dt) {
  if (now >= next_poll) {
    next_poll = now + 0.5;
    CsSettings set;
    CsStatus st;
    cs_snapshot(&set, &st);
    const bool on = set.mode != CS_MODE_LOG && !st.fallback;
    if (!st.ready || on != sched_on) skip_until = now + SKIP_S;
    sched_on = on;
    sched_engaged = st.engaged;
  }
  if (menu_open) {
    skip_until = now + SKIP_S;
    return;
  }
  if (now < skip_until || dt <= 0 || dt > 1.0) return;  // > 1 dtk: game dijeda
  stats[sched_on].add(dt * 1000.0, sched_engaged);
}

void stats_line(int on, char *b, size_t size) {
  const FrameStats &f = stats[on];
  const char *name = on ? "ON " : "OFF";
  if (!f.n) {
    snprintf(b, size, "%s belum ada data", name);
    return;
  }
  int len = snprintf(b, size, "%s %.1f / %.1f / %.1f  %.0fs", name, f.sum_ms / f.n,
                     f.percentile(95), f.percentile(99), f.sum_ms / 1000.0);
  if (on && len > 0 && static_cast<size_t>(len) < size)
    snprintf(b + len, size - len, "  aktif %.0f%%", f.engaged * 100.0 / f.n);
}

// dipanggil saat menu dibuka, jadi tidak ada tulis file di tengah pengukuran
void log_stats() {
  if (!stats[0].n && !stats[1].n) return;
  for (int on = 1; on >= 0; on--) {
    char line[96], b[128];
    stats_line(on, line, sizeof line);
    snprintf(b, sizeof b, "frametime ms rata/p95/p99: %s", line);
    cs_log(b);
  }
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
    const bool is_on = edit.mode != CS_MODE_LOG;
    if (is_on) on_mode = edit.mode;
    if (ImGui::Button(is_on ? "Scheduler: ON" : "Scheduler: OFF", ImVec2(-FLT_MIN, 0))) {
      if (is_on) edit.mode = CS_MODE_LOG;  // OFF = mode log, prioritas dipulihkan
      else edit.mode = on_mode;
      commit = true;
    }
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

    ImGui::Separator();
    ImGui::TextUnformatted("Frametime ms: rata / p95 / p99");
    for (int on = 1; on >= 0; on--) {
      char line[96];
      stats_line(on, line, sizeof line);
      ImGui::TextUnformatted(line);
    }
    if (ImGui::Button("Reset angka")) stats[0] = stats[1] = FrameStats{};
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
      !eglQuerySurface(dpy, surface, EGL_HEIGHT, &h) || w <= 0 || h <= 0)
    return;  // surface belum siap: jangan inisialisasi apa pun

  std::lock_guard<std::mutex> lock(ui_mu);
  struct UiScope {
    UiScope() { in_ui = true; }
    ~UiScope() { in_ui = false; }
  } ui_scope;  // on_touch/consume_native di thread ini tidak boleh mengunci ui_mu lagi
  if (ctx != egl_ctx) {  // sekali per EGL context (context baru = objek GL lama tidak berlaku)
    egl_ctx = ctx;
    editing = false;
    if (!init_imgui(h)) imgui = nullptr;
  }
  if (!imgui) return;
  ImGui::SetCurrentContext(imgui);

  ImGuiIO &io = ImGui::GetIO();
  io.DisplaySize = ImVec2(static_cast<float>(w), static_cast<float>(h));
  const double now = mono();
  const double dt = last_frame > 0 ? now - last_frame : 0;
  io.DeltaTime = dt > 0 ? static_cast<float>(dt) : 1.0f / 60;
  last_frame = now;
  record_frame(now, dt);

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
  if (menu_open && !menu_was_open) log_stats();
  menu_was_open = menu_open;
  if (menu_open) draw_menu();
  else editing = false;
  ImGui::Render();
  ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

  glColorMask(mask[0], mask[1], mask[2], mask[3]);
  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(pbo));
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(fbo));

  if (!first_frame_logged) {
    first_frame_logged = true;
    char b[48];
    snprintf(b, sizeof b, "%dx%d", static_cast<int>(w), static_cast<int>(h));
    logf("frame ImGui pertama dirender", b);
  }
}

// Hanya dipanggil dari hook_swap saat loop trampoline terbukti (stack akan habis).
// Memulihkan byte asli lalu memanggil fungsi aslinya langsung. Trampoline lama tetap hidup
// (DobbyDestroy tidak membebaskannya), jadi thread lain yang masih di dalam hook tetap aman.
EGLBoolean bypass_swap(EGLDisplay dpy, EGLSurface surface) {
  active = false;
  swap_bad = true;
  if (!swap_hooked.exchange(false)) return EGL_TRUE;  // thread lain sedang/sudah melepas: lewati frame ini
  DobbyDestroy(swap_target);
  logf("loop trampoline eglSwapBuffers terdeteksi, hook dilepas", nullptr);
  return reinterpret_cast<SwapFn>(swap_target)(dpy, surface);
}

EGLBoolean hook_swap(EGLDisplay dpy, EGLSurface surface) {
  // Dibaca sekali. DobbyHook baru mengisi orig_swap SESUDAH patch aktif, jadi sempat null.
  const SwapFn orig = orig_swap;
  if (!orig) return EGL_TRUE;
  if (swap_nest >= MAX_NEST) return bypass_swap(dpy, surface);
  HookScope scope(swap_nest);
  if (scope.outer) {  // UI hanya di hook terluar, dan SELALU sebelum swap asli
    if (!swap_seen.exchange(true)) logf("eglSwapBuffers dipanggil pertama kali", nullptr);
    if (active) render(dpy, surface);
  }
  return orig(dpy, surface);  // selalu lewat trampoline; jangan panggil swap_target dari sini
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
  if (!active || in_ui) return false;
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
  if (!active || in_ui || preloader_seen || AInputEvent_getType(ev) != AINPUT_EVENT_TYPE_MOTION ||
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

// Sama seperti bypass_swap, untuk AInputQueue_getEvent. -1 = tidak ada event (aman).
int32_t bypass_event(AInputQueue *queue, AInputEvent **out) {
  event_bad = true;
  if (!event_hooked.exchange(false)) return -1;
  DobbyDestroy(event_target);
  logf("loop trampoline AInputQueue_getEvent terdeteksi, hook dilepas", nullptr);
  return reinterpret_cast<GetEventFn>(event_target)(queue, out);
}

int32_t hook_get_event(AInputQueue *queue, AInputEvent **out) {
  const GetEventFn orig = orig_get_event;
  if (!orig) return -1;
  if (event_nest >= MAX_NEST) return bypass_event(queue, out);
  HookScope scope(event_nest);
  if (!scope.outer) return orig(queue, out);  // nested: teruskan apa adanya, tanpa konsumsi/loop
  int32_t r;
  for (;;) {
    r = orig(queue, out);
    if (r < 0 || !out || !*out || !consume_native(*out)) break;
    AInputQueue_finishEvent(queue, *out, 1);
  }
  return r;
}

/* ---------- pasang / lepas ---------- */

// RTLD_NOLOAD: hanya mengembalikan simbol bila library SUDAH termuat, tidak pernah memuat sendiri
void *symbol(const char *lib, const char *name) {
  void *h = dlopen(lib, RTLD_NOW | RTLD_NOLOAD);
  if (!h) return nullptr;
  void *p = dlsym(h, name);
  dlclose(h);
  return p;
}

bool in_maps(const char *name) {
  FILE *f = fopen("/proc/self/maps", "re");
  if (!f) return false;
  char l[512];
  bool hit = false;
  while (!hit && fgets(l, sizeof l, f)) hit = strstr(l, name) != nullptr;
  fclose(f);
  return hit;
}

bool lib_loaded(const char *name) {
  if (void *h = dlopen(name, RTLD_NOW | RTLD_NOLOAD)) {
    dlclose(h);
    return true;
  }
  return in_maps(name);  // cadangan bila launcher memuat lewat path penuh
}

// tidur dalam potongan 100 ms; false bila diminta berhenti
bool nap(int ms) {
  for (int t = 0; t < ms && !stop_req; t += 100) usleep(100000);
  return !stop_req;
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

bool register_preloader_touch() {
  static bool done;
  if (done) return true;
  using GetFn = PreloaderInput *(*)();
  auto get = reinterpret_cast<GetFn>(dlsym(RTLD_DEFAULT, "GetPreloaderInput"));
  if (!get) get = reinterpret_cast<GetFn>(symbol("libpreloader.so", "GetPreloaderInput"));
  PreloaderInput *input = get ? get() : nullptr;
  if (!input || !input->RegisterTouchCallback) {
    logf("API sentuh preloader tidak ada, pakai hook AInputQueue", nullptr);
    return false;
  }
  pin_library();
  input->RegisterTouchCallback(on_touch);
  done = true;
  logf("sentuhan lewat API preloader", nullptr);
  return true;
}

// Thread latar: menunggu libEGL.so dan libminecraftpe.so benar-benar termuat, baru memasang hook.
// Tidak ada hook di constructor/PLMod_Enable, dan tidak ada hook pthread_create atau thread
// "Rendering Pool". Prioritas thread diatur worker ChunkSched lewat /proc/self/task.
void *installer(void *) {
  pthread_setname_np(pthread_self(), "chunksched-hook");  // mengandung "chunksched": dilindungi
  logf("hook ditunda, menunggu libEGL.so dan libminecraftpe.so", nullptr);
  const double t0 = mono();
  void *egl_swap = nullptr;
  for (;;) {
    if (!egl_swap) egl_swap = symbol("libEGL.so", "eglSwapBuffers");
    if (egl_swap && lib_loaded("libminecraftpe.so")) break;
    if (mono() - t0 > 180) {
      logf("timeout menunggu library, hook tidak dipasang", nullptr);
      installer_done = true;
      return nullptr;
    }
    if (!nap(250)) {
      installer_done = true;
      return nullptr;
    }
  }
  if (!nap(1000)) {  // beri game waktu menyelesaikan inisialisasi render
    installer_done = true;
    return nullptr;
  }

  char b[96];
  orig_swap = nullptr;  // jangan pakai sisa pemasangan sebelumnya
  swap_target = egl_swap;
  swap_hooked = install(swap_target, reinterpret_cast<void *>(hook_swap),
                        reinterpret_cast<void **>(&orig_swap));
  if (!swap_hooked) {
    logf("hook eglSwapBuffers gagal", nullptr);
    installer_done = true;
    return nullptr;
  }
  snprintf(b, sizeof b, "eglSwapBuffers @ %p, %.1f dtk setelah mulai", swap_target, mono() - t0);
  logf("hook terpasang", b);

  // Hook input hanya jadi cadangan: bila API sentuh preloader ada, tidak ada patch tambahan
  // di AInputQueue_getEvent (yang mungkin juga di-hook mod lain, mis. input delay).
  if (!register_preloader_touch() && !event_bad) {
    orig_get_event = nullptr;
    event_target = symbol("libandroid.so", "AInputQueue_getEvent");
    event_hooked = install(event_target, reinterpret_cast<void *>(hook_get_event),
                           reinterpret_cast<void **>(&orig_get_event));
    logf(event_hooked ? "hook AInputQueue_getEvent terpasang" : "hook AInputQueue_getEvent gagal",
         nullptr);
  }
  active = true;
  installer_done = true;
  return nullptr;
}

}  // namespace

extern "C" int overlay_start(void) {
  std::lock_guard<std::mutex> guard(life_mu);
  if (active) return 1;
  if (installer_alive) {
    if (!installer_done) return 1;  // masih menunggu game siap
    pthread_join(installer_thr, nullptr);
    installer_alive = false;
  }
  if (swap_bad) {
    logf("hook eglSwapBuffers dilewati: loop trampoline terdeteksi di sesi ini", nullptr);
    return 0;
  }
  stop_req = false;
  installer_done = false;
  const int e = pthread_create(&installer_thr, nullptr, installer, nullptr);
  if (e) {
    logf("thread pemasang hook gagal dibuat", strerror(e));
    return 0;
  }
  installer_alive = true;
  return 1;  // hook dipasang nanti oleh thread latar
}

extern "C" void overlay_stop(void) {
  {
    std::lock_guard<std::mutex> guard(life_mu);
    stop_req = true;
    if (installer_alive) {
      pthread_join(installer_thr, nullptr);
      installer_alive = false;
    }
  }
  active = false;
  if (swap_hooked.exchange(false)) DobbyDestroy(swap_target);   // exchange: tidak dobel dengan bypass_*
  if (event_hooked.exchange(false)) DobbyDestroy(event_target);
  for (int i = 0; i < 100 && in_flight > 0; i++) usleep(10000);  // tunggu hook yang sedang jalan
  std::lock_guard<std::mutex> lock(ui_mu);
  captured = menu_open = editing = false;
}
