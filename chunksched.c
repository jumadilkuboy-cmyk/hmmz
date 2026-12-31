/* ChunkSched 0.8.0 - penjadwal prioritas thread adaptif + menu in-game */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include "overlay.h"

int __android_log_print(int prio, const char *tag, const char *fmt, ...);

#define VER "0.8.0"
#define MAXT 512
#define MAXCH 64
#define TOPN 8
#define MAXHOT 8                /* thread utama/render yang dipantau run_delay-nya */
#define LOG_MAX (128 * 1024)
#define NOWAIT UINT64_MAX
#define SCAN_ACTIVE 1.0         /* detik antar scan penuh saat aktif */
#define SCAN_WARMUP 2.0         /* 2 menit pertama */
#define SCAN_IDLE 10.0          /* siaga: cari tid baru */
#define EXPORT __attribute__((visibility("default")))
enum { M_LOG = CS_MODE_LOG, M_APPLY = CS_MODE_APPLY, M_ADAPT = CS_MODE_ADAPTIVE };
/* sama dengan PLModInfo di preloader LeviLauncher (pl/legacy/LegacyMod.h) */
typedef struct {
  uint32_t size;
  const char *mod_id, *display_name, *author, *version, *entry_path, *entry_file_name,
      *library_path, *icon_path, *manifest_path, *mod_root_path;
} ModInfo;
static const char *MODE[] = {"log", "apply", "adaptive"};
static const char *PRESET_NAME[CS_NPRESET] = {"balanced", "elytra", "shader", "hemat"};
/* urutan kolom mengikuti enum CS_* di overlay.h */
static const char *KEY_NAME[CS_NKEY] = {"nice", "load_high", "load_low", "interval_ms",
                                        "idle_ms", "hold_ms", "spike_pct", "protect_io"};
static const int KEY_MIN[CS_NKEY] = {2, 20, 10, 100, 100, 1000, 0, 0};
static const int KEY_MAX[CS_NKEY] = {9, 1600, 1600, 60000, 60000, 60000, 90, 1};
static const int PRESETS[CS_NPRESET][CS_NKEY] = {
  {3, 215, 150, 250, 1500, 3000, 16, 1},
  {2, 240, 160, 250, 1500, 2000, 22, 1},
  {3, 210, 150, 250, 1500, 3500, 14, 1},
  {4, 230, 160, 500, 2500, 4000, 20, 1},
};

/* thread yang tidak pernah disentuh (cocok sebagian, tanpa peduli huruf besar) */
static const char *PROT[] = {"render","main","audio","fmod","opensl","sound","binder","hwui",
  "glthread","mali","kgsl","gpu","vulkan","vsync","swap","surface","input","choreo",
  "server","signal catch","finalizer","reference","heaptask","jit ","chunksched","egl","oboe","raknet"};

typedef struct {
  int mode, preset, interval_ms, idle_ms, hold_ms, spike, protect_io, nice, high, low, report, autosel, npat;
  char pat[8][16];
} Cfg;
typedef struct { uint64_t start, cpu, dcpu, wait, dwait; int tid, nice; uint8_t stable, haswait, prot; char name[16]; } Th;
typedef struct { uint64_t start; int tid, orig, set, dropped; } Ch;
typedef struct { uint64_t wait; int tid; uint8_t hot, seen; } Pc; /* cache tid [dilindungi] */

static Cfg cfg;
static Th snap[2][MAXT];
static Ch ch[MAXCH];
static Pc pc[MAXT];
static int npc;
static DIR *taskdir;            /* /proc/self/task, hanya dipakai thread worker */
static int taskfd = -1;
static int nch, fallback, broken, engaged, hi, setfail, full_warned, proven, used_nice;
static uint64_t first_tick;
static double armed_at;
static char mod_root[850], conf_path[960], guard_path[960], log_path[960], tmp_path[980];
static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;
static int log_broken;
static pthread_t thr;
static pthread_mutex_t life = PTHREAD_MUTEX_INITIALIZER, mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv;
static pthread_once_t cv_once = PTHREAD_ONCE_INIT;
static int running, stopping;
/* dibagi dengan overlay, dijaga mu. cfg sendiri hanya disentuh thread worker. */
static CsSettings shared_set;
static CsStatus shared_st;
static int ui_dirty;

static int write_all(int fd, const char *p, size_t n) {
  while (n) {
    ssize_t w = write(fd, p, n);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return 0;
    p += w;
    n -= (size_t)w;
  }
  return 1;
}

static int open_log(void) {
  return open(log_path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0664);
}

static void to_file(const char *msg) {
  time_t t = time(NULL);
  struct tm tm;
  localtime_r(&t, &tm);
  char line[1200];
  int n = snprintf(line, sizeof line, "%02d-%02d %02d:%02d:%02d %s\n", tm.tm_mon + 1, tm.tm_mday,
                   tm.tm_hour, tm.tm_min, tm.tm_sec, msg);
  if (n >= (int)sizeof line) n = sizeof line - 1;
  pthread_mutex_lock(&log_mu);
  int fd = open_log();
  struct stat st;
  if (fd >= 0 && !fstat(fd, &st) && st.st_size + n > LOG_MAX && ftruncate(fd, 0))
    __android_log_print(5, "ChunkSched", "log tidak bisa di-reset: %s", strerror(errno));
  int ok = fd >= 0 && write_all(fd, line, (size_t)n);
  int err = errno;
  if (fd >= 0) close(fd);
  if (!ok && !log_broken)
    __android_log_print(6, "ChunkSched", "log tidak bisa ditulis: %s: %s", log_path, strerror(err));
  log_broken = !ok;
  pthread_mutex_unlock(&log_mu);
}

/* ke logcat dan ke <folder mod>/config/chunksched.log (di-reset di 128 KB) */
__attribute__((format(printf, 1, 2))) static void say(const char *fmt, ...) {
  char b[1100];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(b, sizeof b, fmt, ap);
  va_end(ap);
  __android_log_print(4, "ChunkSched", "%s", b);
  if (log_path[0]) to_file(b);
}

static const char CONF_HEAD[] =
    "# ChunkSched. File ini dibaca ulang otomatis saat disimpan.\n"
    "# Menu in-game menulis ulang file ini (komentar buatan sendiri tidak dipertahankan).\n"
    "# mode: adaptive (otomatis saat beban tinggi), apply (selalu), log (hanya mencatat, isi report=1)\n"
    "# preset: balanced, elytra, shader, hemat\n"
    "# Baris di bawah ini menimpa nilai preset bila diisi (hapus tanda #):\n"
    "# nice (2-9), load_high, load_low, interval_ms, idle_ms, hold_ms,\n"
    "# spike_pct (0=mati), protect_io (1=thread leveldb dilindungi)\n"
    "# thread=auto memilih worker sibuk sendiri; atau thread=NamaThread (maks 8 baris)\n";
static const char DEFAULT_CONF_BODY[] = "mode=adaptive\npreset=balanced\nreport=0\nthread=auto\n";

/* root = folder mod asli, bukan salinan .so di cache launcher */
static void setup_paths(const char *root) {
  conf_path[0] = guard_path[0] = log_path[0] = 0;
  if (!root[0]) return;
  char dir[900];
  snprintf(dir, sizeof dir, "%s/config", root);
  if (mkdir(dir, 0775) && errno != EEXIST) {
    __android_log_print(6, "ChunkSched", "tidak bisa membuat %s: %s", dir, strerror(errno));
    return;
  }
  snprintf(conf_path, sizeof conf_path, "%s/chunksched.conf", dir);
  snprintf(guard_path, sizeof guard_path, "%s/.guard", dir);
  snprintf(tmp_path, sizeof tmp_path, "%s.tmp", guard_path);
  snprintf(log_path, sizeof log_path, "%s/chunksched.log", dir);
  char old[980]; /* sisa rotasi versi lama */
  snprintf(old, sizeof old, "%s.old", log_path);
  unlink(old);
  int fd = open(conf_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0664);
  if (fd >= 0) {
    if (!write_all(fd, CONF_HEAD, sizeof CONF_HEAD - 1) ||
        !write_all(fd, DEFAULT_CONF_BODY, sizeof DEFAULT_CONF_BODY - 1))
      say("config bawaan gagal ditulis: %s", strerror(errno));
    close(fd);
  }
}

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}

static char *trim(char *s) {
  while (isspace((unsigned char)*s)) s++;
  char *e = s + strlen(s);
  while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
  return s;
}

static int set_int(const char *k, const char *v, int *out, int min, int max) {
  char *end;
  errno = 0;
  long n = strtol(v, &end, 10);
  if (end == v || *end || errno) { say("config: %s=\"%s\" bukan angka, diabaikan", k, v); return 0; }
  *out = n < min ? min : n > max ? max : (int)n;
  return 1;
}

static void cfg_values(const int *v) {
  cfg.nice = v[CS_NICE];
  cfg.high = v[CS_HIGH];
  cfg.low = v[CS_LOW];
  cfg.interval_ms = v[CS_INTERVAL];
  cfg.idle_ms = v[CS_IDLE];
  cfg.hold_ms = v[CS_HOLD];
  cfg.spike = v[CS_SPIKE];
  cfg.protect_io = v[CS_IO];
}

static void cfg_export(CsSettings *s) {
  *s = (CsSettings){.mode = cfg.mode, .preset = cfg.preset,
                    .v = {cfg.nice, cfg.high, cfg.low, cfg.interval_ms, cfg.idle_ms,
                          cfg.hold_ms, cfg.spike, cfg.protect_io}};
}

static void cfg_clamp(void) {
  if (cfg.idle_ms < cfg.interval_ms) cfg.idle_ms = cfg.interval_ms;
  if (!cfg.npat) cfg.autosel = 1;
  if (cfg.low >= cfg.high) cfg.low = cfg.high * 7 / 10;
}

/* preset jadi dasar; key yang ditulis eksplisit menimpanya, di baris mana pun */
static void load_cfg(void) {
  cfg = (Cfg){.mode = M_LOG, .preset = CS_BALANCED};
  cfg_values(PRESETS[CS_BALANCED]);
  int ov[CS_NKEY], has[CS_NKEY] = {0};
  int old_sec = 0; /* key lama "interval" */
  FILE *f = fopen(conf_path, "re");
  if (!f) { say("config tidak terbaca (%s), tetap mode log", conf_path); return; }
  char line[128];
  int skipping = 0;
  while (fgets(line, sizeof line, f)) {
    int whole = strchr(line, '\n') || feof(f);
    if (skipping || !whole) {
      if (!skipping) say("config: baris terlalu panjang, diabaikan");
      skipping = !whole;
      continue;
    }
    char *s = line;
    if (!strncmp(s, "\xef\xbb\xbf", 3)) s += 3;
    s = trim(s);
    char *note = strstr(s, " #"); /* komentar di ujung baris */
    if (note) { *note = 0; s = trim(s); }
    if (!*s || *s == '#') continue;
    char *v = strchr(s, '=');
    if (!v) { say("config: baris tanpa '=' diabaikan: %s", s); continue; }
    *v++ = 0;
    s = trim(s);
    v = trim(v);
    int key = 0;
    while (key < CS_NKEY && strcmp(s, KEY_NAME[key])) key++;
    if (key < CS_NKEY) {
      has[key] |= set_int(s, v, &ov[key], KEY_MIN[key], KEY_MAX[key]);
    } else if (!strcmp(s, "mode")) {
      cfg.mode = !strcmp(v, "apply") ? M_APPLY : !strcmp(v, "adaptive") ? M_ADAPT : M_LOG;
      if (cfg.mode == M_LOG && strcmp(v, "log")) say("config: mode \"%s\" tidak dikenal, pakai log", v);
    } else if (!strcmp(s, "preset")) {
      int p = 0;
      while (p < CS_NPRESET && strcasecmp(v, PRESET_NAME[p])) p++;
      if (p < CS_NPRESET) cfg.preset = p;
      else say("config: preset \"%s\" tidak dikenal", v);
    } else if (!strcmp(s, "interval")) set_int(s, v, &old_sec, 2, 60);
    else if (!strcmp(s, "interval_max")) continue; /* key lama, diabaikan */
    else if (!strcmp(s, "report")) set_int(s, v, &cfg.report, 0, 1);
    else if (!strcmp(s, "thread")) {
      if (!strcmp(v, "auto")) cfg.autosel = 1;
      else if (strlen(v) < 3) say("config: pola \"%s\" terlalu pendek (min 3)", v);
      else if (cfg.npat == 8) say("config: maksimal 8 pola");
      else snprintf(cfg.pat[cfg.npat++], 16, "%.15s", v);
    } else say("config: key \"%s\" tidak dikenal", s);
  }
  fclose(f);
  CsSettings e;
  cfg_values(PRESETS[cfg.preset]);
  cfg_export(&e);
  if (old_sec && !has[CS_INTERVAL]) { /* config lama: ritme tetap seperti dulu */
    e.v[CS_INTERVAL] = old_sec * 1000;
    if (!has[CS_IDLE]) e.v[CS_IDLE] = old_sec * 1000;
  }
  for (int i = 0; i < CS_NKEY; i++)
    if (has[i]) e.v[i] = ov[i];
  cfg_values(e.v);
  cfg_clamp();
}

/* tulis ulang chunksched.conf secara atomik; hanya dipanggil thread worker */
static int save_cfg(void) {
  if (!conf_path[0]) return 0;
  char tmp[980];
  snprintf(tmp, sizeof tmp, "%s.tmp", conf_path);
  FILE *f = fopen(tmp, "we");
  if (!f) { say("config tidak bisa disimpan: %s", strerror(errno)); return 0; }
  CsSettings s;
  cfg_export(&s);
  fputs(CONF_HEAD, f);
  fprintf(f, "mode=%s\npreset=%s\n", MODE[cfg.mode], PRESET_NAME[cfg.preset]);
  for (int i = 0; i < CS_NKEY; i++)
    if (s.v[i] != PRESETS[cfg.preset][i]) fprintf(f, "%s=%d\n", KEY_NAME[i], s.v[i]);
  fprintf(f, "report=%d\n", cfg.report);
  if (cfg.autosel) fputs("thread=auto\n", f);
  for (int i = 0; i < cfg.npat; i++) fprintf(f, "thread=%s\n", cfg.pat[i]);
  int ok = !ferror(f);
  if (fclose(f)) ok = 0;
  if (!ok || rename(tmp, conf_path)) {
    say("config tidak bisa disimpan: %s", strerror(errno));
    unlink(tmp);
    return 0;
  }
  return 1;
}

static ssize_t slurp(int tid, const char *what, char *buf, size_t n) {
  char p[32];
  snprintf(p, sizeof p, "%d/%s", tid, what);
  int fd = openat(taskfd, p, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  ssize_t r = read(fd, buf, n - 1);
  close(fd);
  if (r > 0) buf[r] = 0;
  return r;
}

static int read_thread(int tid, Th *t) {
  char b[512];
  if (slurp(tid, "stat", b, sizeof b) < 1) return 0;
  char *a = strchr(b, '('), *z = strrchr(b, ')');
  if (!a || !z || z < a || z[1] != ' ') return 0;
  memset(t, 0, sizeof *t);
  t->tid = tid;
  size_t len = z - a - 1;
  if (len > 15) len = 15;
  memcpy(t->name, a + 1, len);
  uint64_t ut = 0, st = 0;
  char *p = z + 2;
  for (int field = 3; p && *p; field++) {
    if (field == 14) ut = strtoull(p, NULL, 10);
    else if (field == 15) st = strtoull(p, NULL, 10);
    else if (field == 19) t->nice = atoi(p);
    else if (field == 22) { t->start = strtoull(p, NULL, 10); t->cpu = ut + st; return 1; }
    p = strchr(p, ' ');
    if (p) p++;
  }
  return 0;
}

static int read_wait(int tid, uint64_t *wait) {
  char b[96], *s;
  if (slurp(tid, "schedstat", b, sizeof b) < 1 || !(s = strchr(b, ' '))) return 0;
  *wait = strtoull(s + 1, NULL, 10);
  return 1;
}

static int name_protected(const char *name) {
  if (cfg.protect_io && strcasestr(name, "leveldb")) return 1;
  for (size_t i = 0; i < sizeof PROT / sizeof *PROT; i++)
    if (strcasestr(name, PROT[i])) return 1;
  return 0;
}

static int is_hot(const char *name, int tid) {
  return tid == getpid() || strcasestr(name, "glthread") || strcasestr(name, "renderthread") ||
         strcasestr(name, "main");
}

static Pc *cache_find(int tid) {
  for (int i = 0; i < npc; i++)
    if (pc[i].tid == tid) return &pc[i];
  return NULL;
}

/* antre CPU terburuk di thread utama/render selama dt detik, dalam persen */
static double main_delay(double dt) {
  double worst = 0;
  for (int i = 0, k = 0; i < npc && k < MAXHOT; i++) {
    if (!pc[i].hot) continue;
    k++;
    uint64_t w;
    if (!read_wait(pc[i].tid, &w)) { pc[i].wait = NOWAIT; continue; }
    if (pc[i].wait != NOWAIT && w >= pc[i].wait) {
      double pct = (w - pc[i].wait) / 1e7 / dt;
      if (pct > worst) worst = pct;
    }
    pc[i].wait = w;
  }
  return worst;
}

/* tid yang sudah di-cache tidak dibaca lagi, kecuali report=1 butuh CPU semua thread */
static int scan(Th *cur, const Th *prev, int nprev) {
  if (!taskdir) return -1;
  rewinddir(taskdir);
  for (int i = 0; i < npc; i++) pc[i].seen = 0;
  struct dirent *e;
  int n = 0, total = 0, hint = 0;
  while ((e = readdir(taskdir))) {
    int tid = atoi(e->d_name);
    if (tid <= 0) continue;
    total++;
    Pc *c = cache_find(tid);
    if (c) {
      c->seen = 1;
      if (!cfg.report) continue;
    }
    if (n >= MAXT || !read_thread(tid, &cur[n])) continue;
    Th *t = &cur[n++];
    t->prot = c || name_protected(t->name) || tid == getpid() || tid == gettid();
    if (t->prot && !c && npc < MAXT)
      pc[npc++] = (Pc){.wait = NOWAIT, .tid = tid, .hot = is_hot(t->name, tid), .seen = 1};
    if (cfg.report && read_wait(tid, &t->wait)) t->haswait = 1;
    for (int i = 0; i < nprev; i++) {
      const Th *o = &prev[(hint + i) % nprev];
      if (o->tid != tid || o->start != t->start) continue;
      t->dcpu = t->cpu >= o->cpu ? t->cpu - o->cpu : 0;
      if (t->haswait && o->haswait && t->wait >= o->wait) t->dwait = t->wait - o->wait;
      else t->haswait = t->haswait ? 2 : 0; /* 2: baru ada satu sampel */
      t->stable = !strcmp(t->name, o->name);
      hint = (hint + i + 1) % nprev;
      break;
    }
  }
  int keep = 0; /* buang tid yang sudah mati */
  for (int i = 0; i < npc; i++)
    if (pc[i].seen) pc[keep++] = pc[i];
  npc = keep;
  return total ? n : -1;
}

static int matches(const Th *t, double minticks) {
  for (int i = 0; i < cfg.npat; i++)
    if (strstr(t->name, cfg.pat[i])) return 1;
  if (!cfg.protect_io && strcasestr(t->name, "leveldb")) return t->dcpu >= minticks;
  /* auto: hanya worker yang benar-benar sibuk */
  return cfg.autosel && t->dcpu >= minticks &&
         (strstr(t->name, "Thread-") || strstr(t->name, "Streaming Pool"));
}

static int restore_one(const Ch *c) {
  Th t;
  if (c->dropped || !read_thread(c->tid, &t) || t.start != c->start || t.nice != c->set) return 1;
  if (setpriority(PRIO_PROCESS, c->tid, c->orig)) {
    say("gagal mengembalikan %s (tid %d): %s. Restart game.", t.name, c->tid, strerror(errno));
    return 0;
  }
  say("dipulihkan: %s (tid %d) nice %d", t.name, c->tid, c->orig);
  return 1;
}

/* thread baru mewarisi nice pembuatnya: pulihkan juga anak dari thread yang diturunkan */
static void sweep_children(void) {
  if (!first_tick) return;
  if (!taskdir) return;
  rewinddir(taskdir);
  struct dirent *e;
  while ((e = readdir(taskdir))) {
    Th t;
    int tid = atoi(e->d_name);
    if (tid <= 0 || tid == gettid() || !read_thread(tid, &t)) continue;
    if (t.nice == used_nice && t.start >= first_tick && !setpriority(PRIO_PROCESS, tid, 0))
      say("dipulihkan (turunan): %s (tid %d) nice 0", t.name, tid);
  }
}

static void restore_all(void) {
  int keep = 0;
  for (int i = 0; i < nch; i++)
    if (!restore_one(&ch[i])) { ch[keep++] = ch[i]; broken = fallback = 1; }
  nch = keep;
  sweep_children();
  first_tick = 0;
  engaged = hi = 0;
}

static void fail(const char *why) {
  if (!fallback) say("FALLBACK: %s. Lanjut sebagai mode log.", why);
  fallback = 1;
  restore_all();
}

static int guard_count(void) {
  int c = 0;
  FILE *f = fopen(guard_path, "re");
  if (!f) return 0;
  if (fscanf(f, "%d", &c) != 1) c = 0;
  fclose(f);
  return c;
}

/* penanda crash: dihapus setelah game bertahan 60 detik; sesudah itu tidak dipasang lagi */
static int arm_guard(void) {
  if (proven || armed_at > 0 || !guard_path[0]) return 1;
  int c = guard_count();
  if (c >= 2) { fail("game 2x berhenti sesaat setelah perubahan; hapus config/.guard"); return 0; }
  FILE *f = fopen(tmp_path, "we");
  int ok = f && fprintf(f, "%d\n", c + 1) > 0;
  if (f && fclose(f)) ok = 0;
  if (!ok || rename(tmp_path, guard_path)) {
    say("penanda crash tidak bisa ditulis (%s)", strerror(errno));
    return 1;
  }
  armed_at = now();
  return 1;
}

static int lowered(void) {
  int k = 0;
  for (int i = 0; i < nch; i++) k += !ch[i].dropped;
  return k;
}

static int apply(const Th *s, int n, double minticks) {
  int changed = 0, keep = 0;
  for (int i = 0; i < nch; i++) {
    Ch c = ch[i];
    Th t;
    if (!read_thread(c.tid, &t) || t.start != c.start) continue;
    if (!c.dropped && t.nice != c.set) {
      say("%s (tid %d) diubah pihak lain (nice %d), dibiarkan", t.name, c.tid, t.nice);
      c.dropped = 1;
    } else if (!c.dropped && name_protected(t.name)) {
      if (!restore_one(&c)) { ch[keep++] = c; broken = 1; continue; }
      c.dropped = 1;
    }
    ch[keep++] = c;
  }
  nch = keep;
  if (broken) { fail("pemulihan gagal"); return 0; }
  for (int i = 0; i < n; i++) {
    const Th *t = &s[i];
    if (!t->stable || t->prot || t->nice < 0 || t->nice >= cfg.nice || !matches(t, minticks)) continue;
    int known = 0;
    for (int k = 0; k < nch; k++) known |= ch[k].tid == t->tid && ch[k].start == t->start;
    if (known) continue;
    if (nch == MAXCH) {
      if (!full_warned++) say("batas %d thread tercapai, pola terlalu umum?", MAXCH);
      break;
    }
    if (!arm_guard()) break;
    if (!first_tick) {
      struct timespec ts;
      clock_gettime(CLOCK_BOOTTIME, &ts);
      first_tick = (uint64_t)((ts.tv_sec + ts.tv_nsec / 1e9) * sysconf(_SC_CLK_TCK));
      used_nice = cfg.nice;
    }
    int bad = setpriority(PRIO_PROCESS, t->tid, cfg.nice);
    int err = errno;
    if (!bad) {
      errno = 0;
      bad = getpriority(PRIO_PROCESS, t->tid) != cfg.nice; /* baca balik */
      err = errno ? errno : EPERM;
    }
    if (bad) {
      say("gagal mengubah %s (tid %d): %s", t->name, t->tid, strerror(err));
      if (err != ESRCH && ++setfail > 2) { fail("setpriority berulang kali gagal"); break; }
      continue;
    }
    ch[nch++] = (Ch){t->start, t->tid, t->nice, cfg.nice, 0};
    say("nice %d -> %d (terverifikasi): %s (tid %d)", t->nice, cfg.nice, t->name, t->tid);
    changed++;
  }
  return changed;
}

static void report(const Th *s, int n, double total, double dt, double minticks, long hz) {
  int top[TOPN], k = 0;
  for (int i = 0; i < n; i++) {
    if (!s[i].dcpu) continue;
    int j = k < TOPN ? k++ : TOPN;
    while (j > 0 && s[top[j - 1]].dcpu < s[i].dcpu) { if (j < TOPN) top[j] = top[j - 1]; j--; }
    if (j < TOPN) top[j] = i;
  }
  const char *state = fallback ? "fallback" : cfg.mode == M_ADAPT ? (engaged ? "AKTIF" : "siaga") : "";
  say("--- v%s %s %s | total CPU %.0f%% | %d thread, %d diturunkan ---",
      VER, MODE[cfg.mode], state, total, n, lowered());
  for (int i = 0; i < k; i++) {
    const Th *t = &s[top[i]];
    double pct = t->dcpu * 100.0 / hz / dt;
    char w[16] = "-";
    if (t->haswait == 1) snprintf(w, sizeof w, "%.1f%%", t->dwait / 1e7 / dt);
    int can = !t->prot && t->nice >= 0 && t->nice < cfg.nice;
    const char *tag = t->prot ? "[dilindungi]" : can && matches(t, minticks) ? "[target]"
                      : can && pct >= 5 && t->stable ? "[kandidat]" : "";
    say("%5.1f%% antre=%-6s nice=%-3d tid=%-6d %-15s %s", pct, w, t->nice, t->tid, t->name, tag);
  }
}

static void find_mods(void) {
  FILE *f = fopen("/proc/self/maps", "re");
  if (!f) return;
  char l[512];
  int cat = 0, sod = 0;
  while (fgets(l, sizeof l, f)) {
    cat |= strcasestr(l, "catalyst") != NULL;
    sod |= strcasestr(l, "sodium") && !strstr(l, "/libsodium.so"); /* bukan libsodium kripto */
  }
  fclose(f);
  say("mod lain terlihat: Catalyst=%s Sodium+=%s", cat ? "ya" : "tidak", sod ? "ya" : "tidak");
}

static uint64_t conf_stamp(void) {
  struct stat st;
  if (stat(conf_path, &st)) return 0;
  return (uint64_t)st.st_mtim.tv_sec * 1000000000u + st.st_mtim.tv_nsec + st.st_size;
}

static int sleep_for(int ms) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  ts.tv_sec += ms / 1000;
  ts.tv_nsec += (ms % 1000) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
  pthread_mutex_lock(&mu);
  while (!stopping && !ui_dirty && pthread_cond_timedwait(&cv, &mu, &ts) == 0) {}
  int go = !stopping;
  pthread_mutex_unlock(&mu);
  return go;
}

/* CPU seluruh proses: satu syscall, tanpa membaca /proc */
static double proc_cpu(void) {
  struct timespec t;
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}

static void publish_settings(void) {
  pthread_mutex_lock(&mu);
  if (!ui_dirty) cfg_export(&shared_set); /* jangan timpa perubahan yang belum diproses */
  shared_st.ready = 1;
  pthread_mutex_unlock(&mu);
}

static void publish_status(double load) {
  int act = !fallback && (cfg.mode == M_APPLY || (cfg.mode == M_ADAPT && engaged));
  pthread_mutex_lock(&mu);
  shared_st.engaged = act;
  shared_st.fallback = fallback;
  shared_st.lowered = lowered();
  shared_st.load = load;
  pthread_mutex_unlock(&mu);
}

/* perubahan dari menu. Prioritas hanya dipulihkan bila cara memilih/menurunkan thread berubah. */
static void apply_ui(void) {
  CsSettings s;
  pthread_mutex_lock(&mu);
  int dirty = ui_dirty;
  s = shared_set;
  ui_dirty = 0;
  pthread_mutex_unlock(&mu);
  if (!dirty) return;
  for (int i = 0; i < CS_NKEY; i++) {
    if (s.v[i] < KEY_MIN[i]) s.v[i] = KEY_MIN[i];
    if (s.v[i] > KEY_MAX[i]) s.v[i] = KEY_MAX[i];
  }
  if (s.mode < M_LOG || s.mode > M_ADAPT) s.mode = M_LOG;
  if (s.preset < 0 || s.preset >= CS_NPRESET) s.preset = CS_BALANCED;
  int reset = s.mode != cfg.mode || s.v[CS_NICE] != cfg.nice || s.v[CS_IO] != cfg.protect_io;
  if (reset) {
    restore_all();
    if (s.v[CS_IO] != cfg.protect_io) npc = 0;
    setfail = full_warned = 0;
  }
  cfg.mode = s.mode;
  cfg.preset = s.preset;
  cfg_values(s.v);
  cfg_clamp();
  save_cfg();
  publish_settings();
  say("menu: mode=%s preset=%s nice=%d spike=%d%% hold=%dms protect_io=%d", MODE[cfg.mode],
      PRESET_NAME[cfg.preset], cfg.nice, cfg.spike, cfg.hold_ms, cfg.protect_io);
}

void cs_snapshot(CsSettings *set, CsStatus *st) {
  pthread_mutex_lock(&mu);
  if (set) *set = shared_set;
  if (st) *st = shared_st;
  pthread_mutex_unlock(&mu);
}

static void cv_init(void) {
  pthread_condattr_t ca;
  pthread_condattr_init(&ca);
  pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
  pthread_cond_init(&cv, &ca);
  pthread_condattr_destroy(&ca);
}

void cs_submit(const CsSettings *set) {
  pthread_once(&cv_once, cv_init);
  pthread_mutex_lock(&mu);
  shared_set = *set;
  ui_dirty = 1;
  pthread_cond_signal(&cv);
  pthread_mutex_unlock(&mu);
}

void cs_preset_fill(CsSettings *set, int preset) {
  if (preset < 0 || preset >= CS_NPRESET) return;
  set->preset = preset;
  memcpy(set->v, PRESETS[preset], sizeof set->v);
}

int cs_preset_match(const CsSettings *set) {
  for (int p = 0; p < CS_NPRESET; p++)
    if (!memcmp(set->v, PRESETS[p], sizeof set->v)) return p;
  return -1;
}

void cs_log(const char *msg) { say("%s", msg); }

static void start_message(void) {
  say("mulai v%s: mode=%s interval=%d/%dms nice=%d aktif>=%d%% lepas<=%d%% spike=%d%% protect_io=%d "
      "target=%s+%d pola", VER, MODE[cfg.mode], cfg.interval_ms, cfg.idle_ms, cfg.nice, cfg.high,
      cfg.low, cfg.spike, cfg.protect_io, cfg.autosel ? "auto" : "manual", cfg.npat);
}

static void *worker(void *arg) {
  (void)arg;
  pthread_setname_np(pthread_self(), "chunksched");
  prctl(PR_SET_TIMERSLACK, 50000000UL, 0, 0, 0);
  nch = npc = fallback = broken = engaged = hi = setfail = full_warned = proven = 0;
  first_tick = 0;
  armed_at = 0;
  taskdir = opendir("/proc/self/task");
  taskfd = taskdir ? dirfd(taskdir) : -1;
  if (!taskdir) say("gagal membuka /proc/self/task: %s", strerror(errno));
  uint64_t stamp = conf_stamp();
  load_cfg();
  publish_settings();
  start_message();
  /* uji nyata: bisakah nice dinaikkan lalu dikembalikan ke 0 di perangkat ini? */
  setpriority(PRIO_PROCESS, 0, 10);
  int can_restore = !setpriority(PRIO_PROCESS, 0, 0);
  int why = errno;
  setpriority(PRIO_PROCESS, 0, 10);
  say("uji pemulihan prioritas: %s%s%s", can_restore ? "OK" : "GAGAL", can_restore ? "" : " ",
      can_restore ? "" : strerror(why));
  if (!can_restore) fail("perangkat tidak mengizinkan prioritas dipulihkan");
  else if (cfg.mode != M_LOG && guard_path[0] && guard_count() >= 2)
    fail("game 2x berhenti sesaat setelah perubahan; hapus config/.guard");
  long hz = sysconf(_SC_CLK_TCK);
  int cur = 0, nprev = scan(snap[0], NULL, 0), first = 1;
  if (nprev < 0) nprev = 0;
  double start = now(), last = start, scanned = start, next_report = start, cpu = proc_cpu();
  double load = 0, busy_at = start; /* load: CPU yang dihaluskan */
  int delay_ms = cfg.idle_ms;
  while (sleep_for(delay_ms)) { /* cek cepat: stat, clock_gettime, schedstat thread utama */
    uint64_t s2 = conf_stamp();
    if (s2 && s2 != stamp) { /* config disimpan: terapkan tanpa restart game */
      stamp = s2;
      restore_all();
      load_cfg();
      npc = 0; /* protect_io/report bisa berubah */
      publish_settings();
      say("config dimuat ulang");
      start_message();
      fallback = broken || !can_restore;
      setfail = full_warned = 0;
      next_report = 0;
    }
    pthread_mutex_lock(&mu);
    int changed = ui_dirty;
    pthread_mutex_unlock(&mu);
    if (changed) { /* jangan ukur beban dari jeda yang terpotong */
      apply_ui();
      stamp = conf_stamp(); /* tulisan sendiri bukan perubahan dari luar */
      publish_status(load);
      delay_ms = cfg.interval_ms;
      continue;
    }
    double t = now(), c = proc_cpu(), dt = t - last;
    if (dt <= 0) continue;
    double total = (c - cpu) * 100 / dt;
    load += (total - load) * dt / (dt + 0.5);
    last = t;
    cpu = c;
    if (armed_at > 0 && t - armed_at >= 60) { unlink(guard_path); armed_at = 0; proven = 1; }

    int acting = cfg.mode != M_LOG && !fallback, fresh = 0;
    if (acting && cfg.mode == M_ADAPT) {
      double delay = cfg.spike ? main_delay(dt) : 0;
      int spike = cfg.spike && delay >= cfg.spike;
      hi = load >= cfg.high ? hi + 1 : 0;
      if (spike || load > cfg.low) busy_at = t;
      if (!engaged && (spike || hi >= 2)) {
        engaged = fresh = 1;
        busy_at = t;
        if (spike) say("adaptive: AKTIF (antre thread utama %.0f%% >= %d%%)", delay, cfg.spike);
        else say("adaptive: AKTIF (CPU %.0f%% >= %d%%)", load, cfg.high);
      } else if (engaged && (t - busy_at) * 1000 >= cfg.hold_ms) {
        say("adaptive: LEPAS (CPU %.0f%% <= %d%%)", load, cfg.low);
        restore_all();
      }
    }
    int act = acting && (cfg.mode == M_APPLY || engaged);
    delay_ms = act || (acting && hi) ? cfg.interval_ms : cfg.idle_ms;
    int due = cfg.report && t >= next_report;
    double every = act ? SCAN_ACTIVE : t - start < 120 ? SCAN_WARMUP : SCAN_IDLE;
    int need = act || (acting && cfg.mode == M_ADAPT) || t - start < 120;
    /* scan penuh jauh lebih jarang daripada cek cepat */
    if (due || (need && (t - scanned >= every - 0.01 || (fresh && t - scanned >= 0.5)))) {
      int n = scan(snap[!cur], snap[cur], nprev);
      if (n < 0) { say("gagal membaca /proc/self/task: %s", strerror(errno)); scanned = t; continue; }
      cur = !cur;
      nprev = n;
      double st = now(), window = st - scanned, minticks = window * hz * 0.05;
      scanned = st;
      if (first) { find_mods(); first = 0; }
      if (act && n < MAXT && apply(snap[cur], n, minticks)) say("%d thread sedang diturunkan", lowered());
      else if (fresh && !lowered()) say("adaptive: belum ada thread yang memenuhi syarat");
      if (due) { report(snap[cur], n, load, window, minticks, hz); next_report = st + 30; }
    }
    publish_status(load);
  }
  apply_ui(); /* simpan perubahan menu yang masih menunggu */
  restore_all();
  pthread_mutex_lock(&mu);
  shared_st = (CsStatus){0};
  pthread_mutex_unlock(&mu);
  if (armed_at > 0) unlink(guard_path);
  if (taskdir) closedir(taskdir);
  taskdir = NULL;
  taskfd = -1;
  say("berhenti");
  return NULL;
}

static void stop_worker(void) {
  pthread_mutex_lock(&life);
  if (running) {
    pthread_mutex_lock(&mu);
    stopping = 1;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
    pthread_join(thr, NULL);
    running = 0;
  }
  pthread_mutex_unlock(&life);
}

/* cadangan untuk loader yang tidak memberi mod_root_path: folder tempat .so berada */
static void root_from_library(void) {
  Dl_info di;
  if (!dladdr((void *)&running, &di) || !di.dli_fname) return;
  const char *sl = strrchr(di.dli_fname, '/');
  if (sl && sl - di.dli_fname < (ptrdiff_t)sizeof mod_root)
    snprintf(mod_root, sizeof mod_root, "%.*s", (int)(sl - di.dli_fname), di.dli_fname);
}

EXPORT bool PLMod_Load(void *vm, const ModInfo *mi) {
  (void)vm;
  mod_root[0] = 0;
  if (mi && mi->size >= offsetof(ModInfo, mod_root_path) + sizeof mi->mod_root_path &&
      mi->mod_root_path && mi->mod_root_path[0] == '/' && strlen(mi->mod_root_path) < sizeof mod_root)
    snprintf(mod_root, sizeof mod_root, "%s", mi->mod_root_path);
  int from_loader = mod_root[0] != 0;
  if (!from_loader) root_from_library();
  setup_paths(mod_root);
  say("=== ChunkSched %s dimuat ===", VER);
  say("folder mod: %s (%s)", mod_root, from_loader ? "dari launcher" : "perkiraan dari lokasi .so");
  return true;
}

EXPORT bool PLMod_Enable(void) {
  pthread_mutex_lock(&life);
  if (!running) {
    if (!mod_root[0]) { root_from_library(); setup_paths(mod_root); }
    pthread_once(&cv_once, cv_init);
    pthread_mutex_lock(&mu);
    stopping = 0;
    ui_dirty = 0;
    pthread_mutex_unlock(&mu);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 128 * 1024);
    int e = pthread_create(&thr, &a, worker, NULL);
    pthread_attr_destroy(&a);
    if (e) say("gagal membuat thread: %s", strerror(e));
    else running = 1;
  }
  if (running && !overlay_start()) say("menu in-game tidak aktif; scheduler tetap jalan");
  int ok = running;
  pthread_mutex_unlock(&life);
  return ok;
}

EXPORT bool PLMod_Disable(void) { overlay_stop(); stop_worker(); return true; }
EXPORT bool PLMod_Unload(void) { overlay_stop(); stop_worker(); return true; }

__attribute__((constructor)) static void on_load(void) {
  __android_log_print(4, "ChunkSched", "library v%s dimuat", VER);
}
