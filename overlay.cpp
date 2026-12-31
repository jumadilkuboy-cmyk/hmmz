// ChunkSched 0.8.0 - menu in-game (C++17)
#include "overlay.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/input.h>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <sys/mman.h>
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
#include <new>

#include "dobby.h"
#include "imgui.h"
#include "imgui_impl_android.h"
#include "imgui_impl_opengl3.h"
#include "imgui_internal.h"  // InputEventsQueue: masih ada event yang belum diproses?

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
void *event_target;  // hook inline hanya untuk AInputQueue_getEvent (cadangan); swap lewat GOT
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
static thread_local bool in_bypass = false;  // thread ini sedang di jalur pemutus loop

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

// ImGui tidak thread-safe: hanya thread render (dan overlay_stop) yang menyentuhnya, di bawah ui_mu.
// Thread input TIDAK PERNAH mengunci ui_mu; ia hanya menaruh event di antrean (in_mu) lalu kembali.
std::mutex ui_mu;
ImGuiContext *imgui;
EGLContext egl_ctx = EGL_NO_CONTEXT;
int context_inits;
bool first_frame_logged;
float scale = 1.0f;
double last_frame;
Rect pill_rect, menu_rect;
ImVec2 pill_pos(16.0f, 16.0f);
bool menu_open, pill_dragged, editing;
CsSettings edit;

// Cache draw data: UI hanya disusun ulang bila ada yang berubah, selebihnya digambar ulang apa adanya.
constexpr int SETTLE_FRAMES = 8;      // frame tambahan setelah input (event bertahap, auto-resize)
constexpr double MENU_REFRESH = 0.1;  // menu terbuka tanpa sentuhan: angka status diperbarui 10x/detik
bool have_draw;
int settle;
double last_build;

/* ---------- antrean sentuhan ---------- */
// in_mu hanya dipegang sangat singkat (tanpa GL, ImGui, atau I/O di dalamnya).
enum class Touch : uint8_t { Down, Move, Up, Cancel };
struct TouchEvent {
  Touch type;
  float x, y;
};
constexpr int QUEUE_CAP = 64;
std::mutex in_mu;
TouchEvent queue_buf[QUEUE_CAP];             // dijaga in_mu
int queue_len;                               // dijaga in_mu
bool captured;                               // dijaga in_mu
int captured_id;                             // dijaga in_mu
Rect hit_pill, hit_menu;                     // dijaga in_mu: salinan posisi UI untuk uji sentuh
std::atomic<bool> ui_ready{false};

// in_mu harus sudah dikunci
void push_touch(Touch type, float x, float y) {
  if (type == Touch::Move && queue_len && queue_buf[queue_len - 1].type == Touch::Move) {
    queue_buf[queue_len - 1] = {type, x, y};  // cukup posisi terbaru
    return;
  }
  if (queue_len == QUEUE_CAP) {  // render berhenti lama: buang antrean, lepaskan tombol
    queue_len = 0;
    queue_buf[queue_len++] = {Touch::Cancel, 0, 0};
    if (type != Touch::Down) return;
  }
  queue_buf[queue_len++] = {type, x, y};
}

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

struct StatsLog {
  char text[2][128];
};

void *write_stats(void *arg) {
  pthread_setname_np(pthread_self(), "chunksched-log");
  auto *log = static_cast<StatsLog *>(arg);
  for (const auto &line : log->text) cs_log(line);
  delete log;
  in_flight--;
  return nullptr;
}

// dipanggil saat menu dibuka; tulis file di thread terpisah supaya frame tidak tersendat
void log_stats() {
  if (!stats[0].n && !stats[1].n) return;
  auto *log = new (std::nothrow) StatsLog;
  if (!log) return;
  for (int on = 1; on >= 0; on--) {
    char line[96];
    stats_line(on, line, sizeof line);
    snprintf(log->text[1 - on], sizeof log->text[0], "frametime ms rata/p95/p99: %s", line);
  }
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_t thr;
  in_flight++;  // overlay_stop menunggu thread ini selesai
  if (pthread_create(&thr, &attr, write_stats, log)) {
    in_flight--;
    delete log;
  }
  pthread_attr_destroy(&attr);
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

void release_touch(ImGuiIO &io, bool cancel) {
  if (cancel) io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);  // jangan dihitung klik
  io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
  io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
}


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

// Di bawah ui_mu. Pindahkan antrean sentuhan ke ImGui; true bila ada event baru.
bool feed_touches(ImGuiIO &io) {
  TouchEvent ev[QUEUE_CAP];
  int n;
  {
    std::lock_guard<std::mutex> lock(in_mu);
    n = queue_len;
    memcpy(ev, queue_buf, sizeof(TouchEvent) * n);
    queue_len = 0;
  }
  for (int i = 0; i < n; i++) {
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    switch (ev[i].type) {
      case Touch::Down:
        io.AddMousePosEvent(ev[i].x, ev[i].y);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        break;
      case Touch::Move:
        io.AddMousePosEvent(ev[i].x, ev[i].y);
        break;
      case Touch::Up:
        io.AddMousePosEvent(ev[i].x, ev[i].y);
        release_touch(io, false);
        break;
      case Touch::Cancel:
        release_touch(io, true);
        break;
    }
  }
  return n > 0;
}

// Di bawah ui_mu. Susun ulang seluruh UI.
void build_ui(double now) {
  ImGuiIO &io = ImGui::GetIO();
  io.DeltaTime = last_build > 0 && now > last_build ? static_cast<float>(now - last_build) : 1.0f / 60;
  last_build = now;

  ImGui_ImplOpenGL3_NewFrame();
  ImGui::NewFrame();
  draw_pill();
  if (menu_open && !menu_was_open) log_stats();
  menu_was_open = menu_open;
  if (menu_open) draw_menu();
  else editing = false;
  ImGui::Render();
  have_draw = true;

  std::lock_guard<std::mutex> lock(in_mu);
  hit_pill = pill_rect;
  hit_menu = menu_open ? menu_rect : Rect{};
}

void render(EGLDisplay dpy, EGLSurface surface) {
  const EGLContext ctx = eglGetCurrentContext();
  EGLint w = 0, h = 0;
  if (ctx == EGL_NO_CONTEXT || !eglQuerySurface(dpy, surface, EGL_WIDTH, &w) ||
      !eglQuerySurface(dpy, surface, EGL_HEIGHT, &h) || w <= 0 || h <= 0)
    return;  // surface belum siap: jangan inisialisasi apa pun

  std::lock_guard<std::mutex> lock(ui_mu);
  if (ctx != egl_ctx) {  // sekali per EGL context (context baru = objek GL lama tidak berlaku)
    egl_ctx = ctx;
    editing = false;
    have_draw = false;
    settle = SETTLE_FRAMES;
    ui_ready = false;
    if (!init_imgui(h)) imgui = nullptr;
    ui_ready = imgui != nullptr;
  }
  if (!imgui) return;
  ImGui::SetCurrentContext(imgui);

  ImGuiIO &io = ImGui::GetIO();
  const ImVec2 size(static_cast<float>(w), static_cast<float>(h));
  if (size.x != io.DisplaySize.x || size.y != io.DisplaySize.y) {
    io.DisplaySize = size;
    settle = SETTLE_FRAMES;
  }
  const double now = mono();
  const double dt = last_frame > 0 ? now - last_frame : 0;
  last_frame = now;
  record_frame(now, dt);
  if (feed_touches(io)) settle = SETTLE_FRAMES;

  // state yang tidak (selalu) dipulihkan backend ImGui
  GLint fbo = 0, pbo = 0;
  GLboolean mask[4];
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fbo);
  glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &pbo);
  glGetBooleanv(GL_COLOR_WRITEMASK, mask);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

  // jari masih menempel / event bertahap belum habis / menu perlu angka baru
  const bool rebuild = !have_draw || settle > 0 || io.MouseDown[0] ||
                       imgui->InputEventsQueue.Size > 0 ||
                       (menu_open && now - last_build >= MENU_REFRESH);
  if (rebuild) {
    if (settle > 0) settle--;
    build_ui(now);
  }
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

/* ---------- GOT hook eglSwapBuffers (tanpa patch kode) ---------- */
// Yang diubah hanya satu slot pointer di tabel impor libminecraftpe.so. Badan fungsi
// eglSwapBuffers di libEGL.so tidak disentuh, jadi tidak bisa bentrok dengan hook inline
// mod lain (preloader, Catalyst, sodium) dan tidak ada trampoline yang bisa berputar balik.

constexpr uint32_t kRelJumpSlot = 1026;  // R_AARCH64_JUMP_SLOT
constexpr uint32_t kRelGlobDat = 1025;   // R_AARCH64_GLOB_DAT
constexpr int MAX_SLOTS = 4;
constexpr uint32_t kDtAndroidRela = 0x6000000f;  // DT_ANDROID_RELA (relokasi packed)

void **got_slots[MAX_SLOTS];
int got_count;

EGLBoolean hook_swap(EGLDisplay dpy, EGLSurface surface);

struct GotQuery {
  const char *module;       // potongan path modul; nullptr = semua modul (hanya melapor)
  const char *symbol;
  void *real;               // eglSwapBuffers asli dari libEGL.so (untuk slot lazy yang belum di-resolve)
  void *replacement;
  bool patch;
  bool packed;
  int hits;
  char who[200];            // modul pengimpor (mode lapor)
};

struct Img {
  uintptr_t bias = 0;
  const ElfW(Sym) *symtab = nullptr;
  const char *strtab = nullptr;
  const ElfW(Rela) *jmprel = nullptr, *rela = nullptr;
  size_t jmprel_sz = 0, rela_sz = 0;
  bool packed = false;
};

// Parser ELF64 mandiri: .dynamic -> DT_SYMTAB/DT_STRTAB/DT_JMPREL(.rela.plt)/DT_RELA(.rela.dyn)
bool parse_img(const dl_phdr_info *info, Img &im) {
  im = Img();
  im.bias = info->dlpi_addr;
  const ElfW(Dyn) *dyn = nullptr;
  for (int i = 0; i < info->dlpi_phnum; i++)
    if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) {
      dyn = reinterpret_cast<const ElfW(Dyn) *>(im.bias + info->dlpi_phdr[i].p_vaddr);
      break;
    }
  if (!dyn) return false;
  // d_ptr bisa berupa vaddr (belum direlokasi) atau alamat mutlak, tergantung linker
  auto fix = [&](uintptr_t p) { return p < im.bias ? p + im.bias : p; };
  for (; dyn->d_tag != DT_NULL; dyn++) {
    const uintptr_t v = static_cast<uintptr_t>(dyn->d_un.d_ptr);
    switch (static_cast<uint64_t>(dyn->d_tag)) {
      case DT_SYMTAB: im.symtab = reinterpret_cast<const ElfW(Sym) *>(fix(v)); break;
      case DT_STRTAB: im.strtab = reinterpret_cast<const char *>(fix(v)); break;
      case DT_JMPREL: im.jmprel = reinterpret_cast<const ElfW(Rela) *>(fix(v)); break;
      case DT_PLTRELSZ: im.jmprel_sz = v; break;
      case DT_RELA: im.rela = reinterpret_cast<const ElfW(Rela) *>(fix(v)); break;
      case DT_RELASZ: im.rela_sz = v; break;
      case kDtAndroidRela: im.packed = true; break;
      default: break;
    }
  }
  return im.symtab && im.strtab;
}

bool in_image(const dl_phdr_info *info, uintptr_t a) {
  for (int i = 0; i < info->dlpi_phnum; i++) {
    const ElfW(Phdr) &p = info->dlpi_phdr[i];
    if (p.p_type != PT_LOAD) continue;
    const uintptr_t lo = info->dlpi_addr + p.p_vaddr;
    if (a >= lo && a < lo + p.p_memsz) return true;
  }
  return false;
}

// proteksi halaman yang memuat addr menurut /proc/self/maps; -1 bila tidak terpetakan
int prot_at(uintptr_t addr) {
  FILE *f = fopen("/proc/self/maps", "re");
  if (!f) return -1;
  char l[1024];
  int prot = -1;
  while (fgets(l, sizeof l, f)) {
    unsigned long lo, hi;
    char perm[5] = {0};
    if (sscanf(l, "%lx-%lx %4s", &lo, &hi, perm) != 3 || addr < lo || addr >= hi) continue;
    prot = (perm[0] == 'r' ? PROT_READ : 0) | (perm[1] == 'w' ? PROT_WRITE : 0) |
           (perm[2] == 'x' ? PROT_EXEC : 0);
    break;
  }
  fclose(f);
  return prot;
}

// Tulis satu slot GOT. GOT biasanya read-only (RELRO): buka sebentar, tulis atomik, kembalikan.
bool got_write(void **slot, void *value) {
  const uintptr_t pg = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
  const uintptr_t page = reinterpret_cast<uintptr_t>(slot) & ~(pg - 1);
  const int prot = prot_at(reinterpret_cast<uintptr_t>(slot));
  if (prot < 0) return false;  // halaman sudah tidak terpetakan (modul di-unload)
  const bool flip = !(prot & PROT_WRITE);
  if (flip && mprotect(reinterpret_cast<void *>(page), pg, prot | PROT_WRITE)) {
    logf("mprotect GOT gagal", strerror(errno));
    return false;
  }
  __atomic_store_n(slot, value, __ATOMIC_RELEASE);
  if (flip) mprotect(reinterpret_cast<void *>(page), pg, prot);
  return true;
}

bool got_patch(void **slot, const dl_phdr_info *info, GotQuery *q) {
  if (got_count >= MAX_SLOTS) return false;
  void *cur = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
  if (cur != q->replacement) {
    // slot lazy yang belum di-resolve masih menunjuk stub PLT di dalam modul itu sendiri
    void *orig = in_image(info, reinterpret_cast<uintptr_t>(cur)) ? q->real : cur;
    if (!orig) return false;
    if (got_count == 0) orig_swap = reinterpret_cast<SwapFn>(orig);  // sebelum slot ditulis
    else if (orig != reinterpret_cast<void *>(orig_swap)) {
      logf("slot GOT lain punya fungsi asli berbeda, dilewati", nullptr);
      return false;
    }
    if (!got_write(slot, q->replacement)) return false;
  }
  got_slots[got_count++] = slot;
  return true;
}

int got_visit(dl_phdr_info *info, size_t, void *arg) {
  auto *q = static_cast<GotQuery *>(arg);
  const char *path = info->dlpi_name ? info->dlpi_name : "";
  if (q->module && !strstr(path, q->module)) return 0;
  Img im;
  if (!parse_img(info, im)) return 0;
  if (im.packed) q->packed = true;
  const ElfW(Rela) *tab[2] = {im.jmprel, im.rela};
  const size_t cnt[2] = {im.jmprel_sz / sizeof(ElfW(Rela)), im.rela_sz / sizeof(ElfW(Rela))};
  for (int t = 0; t < 2; t++) {
    for (size_t i = 0; tab[t] && i < cnt[t]; i++) {
      const ElfW(Rela) &r = tab[t][i];
      const uint32_t type = static_cast<uint32_t>(r.r_info);
      const uint64_t sym = static_cast<uint64_t>(r.r_info) >> 32;
      if ((type != kRelJumpSlot && type != kRelGlobDat) || !sym) continue;
      if (strcmp(im.strtab + im.symtab[sym].st_name, q->symbol)) continue;
      void **slot = reinterpret_cast<void **>(im.bias + r.r_offset);
      if (q->patch) {
        if (got_patch(slot, info, q)) q->hits++;
      } else {
        q->hits++;
        const char *name = strrchr(path, '/');
        name = name ? name + 1 : (path[0] ? path : "(exe)");
        const size_t n = strlen(q->who);
        if (!strstr(q->who, name) && n < sizeof q->who)
          snprintf(q->who + n, sizeof q->who - n, "%s%s", n ? ", " : "", name);
      }
    }
  }
  return 0;
}

// Kembalikan slot ke fungsi asli. Slot yang sudah ditimpa pihak lain dibiarkan: mereka memegang
// hook_swap sebagai fungsi asli mereka, dan hook_swap tetap aman (active=false = pass-through).
void got_restore() {
  for (int i = 0; i < got_count; i++)
    if (__atomic_load_n(got_slots[i], __ATOMIC_ACQUIRE) == reinterpret_cast<void *>(hook_swap) &&
        prot_at(reinterpret_cast<uintptr_t>(got_slots[i])) >= 0)
      got_write(got_slots[i], reinterpret_cast<void *>(orig_swap));
  got_count = 0;
}

// Hanya dari hook_swap saat loop terbukti (stack akan habis): lepas slot, panggil fungsi asli.
EGLBoolean bypass_swap(EGLDisplay dpy, EGLSurface surface, SwapFn orig) {
  active = false;
  swap_bad = true;
  if (in_bypass) return EGL_TRUE;  // orig pun berputar balik ke sini: putus total, lewati frame
  in_bypass = true;
  if (swap_hooked.exchange(false)) {
    got_restore();
    logf("loop eglSwapBuffers terdeteksi, slot GOT dipulihkan", nullptr);
  }
  const EGLBoolean r = orig(dpy, surface);
  in_bypass = false;
  return r;
}

EGLBoolean hook_swap(EGLDisplay dpy, EGLSurface surface) {
  // Dibaca sekali. DobbyHook baru mengisi orig_swap SESUDAH patch aktif, jadi sempat null.
  const SwapFn orig = orig_swap;
  if (!orig) return EGL_TRUE;
  if (swap_nest >= MAX_NEST) return bypass_swap(dpy, surface, orig);
  HookScope scope(swap_nest);
  if (scope.outer) {  // UI hanya di hook terluar, dan SELALU sebelum swap asli
    if (!swap_seen.exchange(true)) logf("eglSwapBuffers dipanggil pertama kali", nullptr);
    if (active) render(dpy, surface);
  }
  return orig(dpy, surface);  // selalu lewat trampoline; jangan panggil swap_target dari sini
}

/* ---------- sentuhan ---------- */

// in_mu harus sudah dikunci
bool over_ui(float x, float y) { return hit_pill.has(x, y) || hit_menu.has(x, y); }

// Jalur utama (LeviLauncher). true = game tidak menerima event ini.
// Hanya gerakan yang DIMULAI oleh jari pertama di atas menu yang diambil.
bool on_touch(int action, int id, float x, float y) {
  preloader_seen = true;
  if (!active || !ui_ready) return false;
  std::lock_guard<std::mutex> lock(in_mu);
  if (action == AMOTION_EVENT_ACTION_DOWN) {
    captured = over_ui(x, y);
    captured_id = id;
  }
  if (!captured) return false;

  if (action == AMOTION_EVENT_ACTION_CANCEL) {
    push_touch(Touch::Cancel, 0, 0);
    captured = false;
    return true;
  }
  if (id == captured_id) {
    if (action == AMOTION_EVENT_ACTION_DOWN) push_touch(Touch::Down, x, y);
    else if (action == AMOTION_EVENT_ACTION_MOVE) push_touch(Touch::Move, x, y);
    else if (action == AMOTION_EVENT_ACTION_UP || action == AMOTION_EVENT_ACTION_POINTER_UP)
      push_touch(Touch::Up, x, y);
  }
  if (action == AMOTION_EVENT_ACTION_UP) captured = false;
  return true;
}

// Jalur cadangan untuk game/loader yang membaca input lewat AInputQueue
bool consume_native(const AInputEvent *ev) {
  if (!active || !ui_ready || preloader_seen || AInputEvent_getType(ev) != AINPUT_EVENT_TYPE_MOTION ||
      (AInputEvent_getSource(ev) & AINPUT_SOURCE_TOUCHSCREEN) != AINPUT_SOURCE_TOUCHSCREEN)
    return false;
  const int raw = AMotionEvent_getAction(ev);
  const int action = raw & AMOTION_EVENT_ACTION_MASK;
  const size_t index = (raw & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
                       AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
  std::lock_guard<std::mutex> lock(in_mu);
  if (action == AMOTION_EVENT_ACTION_DOWN) {
    captured = over_ui(AMotionEvent_getX(ev, 0), AMotionEvent_getY(ev, 0));
    captured_id = AMotionEvent_getPointerId(ev, 0);
  }
  if (!captured) return false;

  if (action == AMOTION_EVENT_ACTION_DOWN) {
    push_touch(Touch::Down, AMotionEvent_getX(ev, 0), AMotionEvent_getY(ev, 0));
  } else if (action == AMOTION_EVENT_ACTION_CANCEL) {
    push_touch(Touch::Cancel, 0, 0);
  } else if (action == AMOTION_EVENT_ACTION_MOVE) {  // ikuti jari yang memulai, bukan indeks 0
    for (size_t i = 0; i < AMotionEvent_getPointerCount(ev); i++)
      if (AMotionEvent_getPointerId(ev, i) == captured_id)
        push_touch(Touch::Move, AMotionEvent_getX(ev, i), AMotionEvent_getY(ev, i));
  } else if ((action == AMOTION_EVENT_ACTION_UP || action == AMOTION_EVENT_ACTION_POINTER_UP) &&
             AMotionEvent_getPointerId(ev, index) == captured_id) {
    push_touch(Touch::Up, AMotionEvent_getX(ev, index), AMotionEvent_getY(ev, index));
  }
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

  char b[256];
  pin_library();  // slot GOT akan menunjuk ke kode .so ini: jangan sampai di-unmap
  GotQuery q{};
  q.module = "libminecraftpe.so";
  q.symbol = "eglSwapBuffers";
  q.real = egl_swap;
  q.replacement = reinterpret_cast<void *>(hook_swap);
  q.patch = true;
  dl_iterate_phdr(got_visit, &q);
  swap_hooked = got_count > 0;
  if (!swap_hooked) {
    GotQuery r{};  // lapor modul mana yang sebenarnya mengimpor eglSwapBuffers
    r.symbol = "eglSwapBuffers";
    dl_iterate_phdr(got_visit, &r);
    snprintf(b, sizeof b, "pengimpor: %s%s", r.who[0] ? r.who : "(tidak ada)",
             q.packed ? " [relokasi android-packed tidak didukung]" : "");
    logf("slot GOT eglSwapBuffers tidak ditemukan di libminecraftpe.so", b);
    installer_done = true;
    return nullptr;
  }
  snprintf(b, sizeof b, "%d slot di libminecraftpe.so, asli=%p, %.1f dtk setelah mulai", got_count,
           reinterpret_cast<void *>(orig_swap), mono() - t0);
  logf("hook GOT eglSwapBuffers terpasang", b);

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
  if (swap_hooked.exchange(false)) got_restore();   // exchange: tidak dobel dengan bypass_swap
  if (event_hooked.exchange(false)) DobbyDestroy(event_target);
  for (int i = 0; i < 100 && in_flight > 0; i++) usleep(10000);  // tunggu hook yang sedang jalan
  std::lock_guard<std::mutex> lock(ui_mu);
  menu_open = editing = have_draw = false;
  settle = SETTLE_FRAMES;
  std::lock_guard<std::mutex> input(in_mu);
  captured = false;
  queue_len = 0;
  hit_menu = Rect{};
}
