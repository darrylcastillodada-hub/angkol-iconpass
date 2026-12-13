// iconpass - PROBE build v0.1
// Changes NOTHING in gameplay. It only watches how the game handles icon passing and writes what it sees to
//   Android/data/com.t2ksports.nba2k20and/files/iconpass_probe.log
// The log answers: where the Pass button is, whether "Pass held" survives a swipe, which logical buttons the
// game checks for each teammate icon, who the icon targets are, and what the game's own pass calls receive.
// The real feature (small swipe icons above the Pass button) is built from those answers.
#include <android/input.h>
#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <atomic>
#include "And64InlineHook.hpp"

#define TAG "IconPassProbe"
static const char *GAME_LIB = "libnba2k20_clean_opt.so";
static const char *PKG_EXT  = "/storage/emulated/0/Android/data/com.t2ksports.nba2k20and";
static const char *PKG_PRIV = "/data/data/com.t2ksports.nba2k20and";

// ---------------------------------------------------------------- log
static char LOGP[220], NOCALLS[220];
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static std::atomic<int> g_lines{0};
static uint64_t g_t0 = 0;
static const int LOG_CAP = 6000;
static volatile const char *g_stage = "init";

static uint64_t now_ms() {
  timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}
static void init_paths() {
  char ext[200], priv[200];
  snprintf(ext, sizeof ext, "%s/files", PKG_EXT);
  snprintf(priv, sizeof priv, "%s/files", PKG_PRIV);
  mkdir(PKG_EXT, 0777); mkdir(ext, 0777); mkdir(priv, 0777);
  const char *dir = access(ext, W_OK) == 0 ? ext : priv;
  snprintf(LOGP, sizeof LOGP, "%s/iconpass_probe.log", dir);
  snprintf(NOCALLS, sizeof NOCALLS, "%s/iconpass_probe_nocalls", dir);
}
static void plog(const char *fmt, ...) {
  int n = g_lines.fetch_add(1);
  if (n > LOG_CAP) return;
  char buf[420];
  va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
  __android_log_print(ANDROID_LOG_INFO, TAG, "%s", buf);
  pthread_mutex_lock(&g_mu);
  if (FILE *f = fopen(LOGP, "a")) {
    fprintf(f, "[%7llu] %s\n", (unsigned long long)(now_ms() - g_t0), buf);
    if (n == LOG_CAP) fprintf(f, "... log is full, nothing more is written ...\n");
    fclose(f);
  }
  pthread_mutex_unlock(&g_mu);
}
static bool allow(std::atomic<int> &c, int cap) { return c.fetch_add(1) < cap; }

// ---------------------------------------------------------------- crash note (chains to the previous handler)
static struct sigaction g_oldsa[NSIG];
static void crash_handler(int sig, siginfo_t *si, void *uc_) {
  sigaction(sig, &g_oldsa[sig], nullptr);
  int fd = open(LOGP, O_WRONLY | O_APPEND | O_CREAT, 0666);
  if (fd >= 0) {
    char b[300]; int n;
#ifdef __aarch64__
    ucontext_t *uc = (ucontext_t *)uc_;
    uintptr_t pc = uc->uc_mcontext.pc;
    Dl_info di; const char *mod = "?"; unsigned long off = 0;
    if (dladdr((void *)pc, &di) && di.dli_fname) { const char *s = strrchr(di.dli_fname, '/'); mod = s ? s + 1 : di.dli_fname; off = pc - (uintptr_t)di.dli_fbase; }
    n = snprintf(b, sizeof b, "CRASH sig=%d fault=%p stage=%s pc=%s+0x%lx\n", sig, si->si_addr, (const char *)g_stage, mod, off);
#else
    (void)uc_;
    n = snprintf(b, sizeof b, "CRASH sig=%d fault=%p stage=%s\n", sig, si->si_addr, (const char *)g_stage);
#endif
    if (write(fd, b, n) < 0) {}
    close(fd);
  }
}
static void install_crash_note() {
  struct sigaction sa; memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = crash_handler; sa.sa_flags = SA_SIGINFO | SA_ONSTACK; sigemptyset(&sa.sa_mask);
  const int sigs[] = {SIGSEGV, SIGABRT, SIGBUS, SIGFPE};
  for (int sg : sigs) sigaction(sg, &sa, &g_oldsa[sg]);
}

// ---------------------------------------------------------------- probe state
// All hooks use one generic shape: eight 64-bit integer arguments in, 64-bit result out, forwarded unchanged.
// That is transparent for every function we watch (they only take pointers / ints / enums / bools).
#define ARGS uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7
#define PASSTHRU a0, a1, a2, a3, a4, a5, a6, a7
typedef uint64_t (*Fn8)(ARGS);
static Fn8 o_held, o_pressed, o_lbHeld, o_lbPressed, o_lbReleased, o_drawIcon, o_startPass, o_procReq, o_compTarget;
typedef uint64_t (*IIFn)(int, int);
static IIFn fn_playerIcon = nullptr, fn_physFromLogical = nullptr;

static std::atomic<int> g_held{0};              // last answer of InputGame_GetIconPassButtonHeld
static std::atomic<int> g_sess{0};              // number of times icon-pass was held
static uint64_t g_heldT0 = 0, g_heldEnd = 0;
static void *g_targets[8];                      // distinct icon targets seen this hold, in the order the game draws them
static int g_nTargets = 0;
static std::atomic<int> c_btn{0}, c_draw{0}, c_start{0}, c_req{0}, c_comp{0}, c_touch{0}, c_pressed{0};

static int target_index(uint64_t p) { for (int i = 0; i < g_nTargets; i++) if ((uint64_t)g_targets[i] == p) return i; return -1; }

// recent touch-downs, so we can tell where the Pass button is when "held" starts
struct Down { int id; float x, y; uint64_t t; };
static Down g_ring[8]; static int g_ringN = 0;
static void ring_push(int id, float x, float y) { g_ring[g_ringN & 7] = {id, x, y, now_ms()}; g_ringN++; }

static void probe_calls(int ctrl) {
  if (access(NOCALLS, F_OK) == 0) { plog("probe: direct calls skipped (iconpass_probe_nocalls exists)"); return; }
  g_stage = "probe_calls";
  if (fn_playerIcon) for (int pos = 0; pos < 7; pos++) plog("GetPlayerIcon(ctrl=%d, position=%d) -> 0x%llx", ctrl, pos, (unsigned long long)fn_playerIcon(ctrl, pos));
  if (fn_physFromLogical) {
    for (int base = 0; base < 48; base += 16) {
      char line[300]; int n = snprintf(line, sizeof line, "logical->physical:");
      for (int b = base; b < base + 16; b++) n += snprintf(line + n, sizeof line - n, " %d:%d", b, (int)(int32_t)fn_physFromLogical(ctrl, b));
      plog("%s", line);
    }
  }
}
static void held_begin(int ctrl) {
  int s = g_sess.fetch_add(1) + 1;
  g_heldT0 = now_ms(); g_nTargets = 0;
  plog("==== ICON-PASS HELD begin #%d (controller %d)", s, ctrl);
  for (int i = 0; i < 8 && i < g_ringN; i++) {
    const Down &d = g_ring[(g_ringN - 1 - i) & 7];
    uint64_t age = g_heldT0 - d.t;
    if (age <= 700) plog("  touch-down candidate for the Pass button: id=%d x=%.0f y=%.0f (%llu ms before)", d.id, d.x, d.y, (unsigned long long)age);
  }
  if (s <= 2) probe_calls(ctrl);
}
static void held_end(int ctrl) {
  g_heldEnd = now_ms();
  char line[200]; int n = snprintf(line, sizeof line, "icon targets in draw order (%d):", g_nTargets);
  for (int i = 0; i < g_nTargets; i++) n += snprintf(line + n, sizeof line - n, " %p", g_targets[i]);
  plog("==== ICON-PASS HELD end (controller %d) after %llu ms | %s", ctrl, (unsigned long long)(g_heldEnd - g_heldT0), line);
}

// ---------------------------------------------------------------- hooks on the game's functions
static uint64_t h_held(ARGS) {
  g_stage = "held";
  uint64_t r = o_held(PASSTHRU);
  int v = ((uint8_t)r) ? 1 : 0;
  int prev = g_held.exchange(v);
  if (v != prev) { if (v) held_begin((int)a0); else held_end((int)a0); }
  return r;
}
static uint64_t h_pressed(ARGS) {
  g_stage = "pressed";
  uint64_t r = o_pressed(PASSTHRU);
  if (((uint8_t)r) && allow(c_pressed, 60)) plog("icon-pass button PRESSED edge (controller %d)", (int)a0);
  return r;
}

// logical digital buttons: remember each (function, controller, button, result, held?) the first time it shows up
static uint64_t g_seen[4096];
static bool first_seen(uint64_t key) {
  uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 40) & 4095;
  for (int i = 0; i < 4096; i++) {
    uint32_t j = (h + i) & 4095;
    if (g_seen[j] == key) return false;
    if (g_seen[j] == 0) { g_seen[j] = key; return true; }
  }
  return false;
}
static void note_btn(int fn, uint64_t ctrl, uint64_t btn, uint64_t r) {
  int held = g_held.load(), res = ((uint8_t)r) ? 1 : 0;
  if (!held && !res) return;                       // idle and false: nothing to learn
  uint64_t key = (1ull << 63) | ((uint64_t)fn << 56) | ((uint64_t)held << 55) | ((uint64_t)res << 54) | ((ctrl & 0xff) << 40) | (uint32_t)btn;
  if (first_seen(key) && allow(c_btn, 400)) {
    static const char *N[3] = {"Held", "Pressed", "Released"};
    plog("BUTTON IsLogicalDigitalButton%s(ctrl=%d, button=%d) -> %d%s", N[fn], (int)ctrl, (int)btn, res, held ? "   [icon-pass held]" : "");
  }
}
static uint64_t h_lbHeld(ARGS)     { g_stage = "lbHeld";     uint64_t r = o_lbHeld(PASSTHRU);     note_btn(0, a0, a1, r); return r; }
static uint64_t h_lbPressed(ARGS)  { g_stage = "lbPressed";  uint64_t r = o_lbPressed(PASSTHRU);  note_btn(1, a0, a1, r); return r; }
static uint64_t h_lbReleased(ARGS) { g_stage = "lbReleased"; uint64_t r = o_lbReleased(PASSTHRU); note_btn(2, a0, a1, r); return r; }

static uint64_t h_drawIcon(ARGS) {
  g_stage = "drawIcon";
  if (target_index(a1) < 0 && g_nTargets < 8) {
    int i = g_nTargets++; g_targets[i] = (void *)a1;
    if (allow(c_draw, 150)) plog("ICON target #%d: actor=%p  (drawn for passer=%p, extra arg=%u)", i, (void *)a1, (void *)a0, (unsigned)a2);
  }
  return o_drawIcon(PASSTHRU);
}
static uint64_t h_startPass(ARGS) {
  g_stage = "startPass";
  if (allow(c_start, 200)) plog("PASS START  from=%p to=%p type=%u | icon-held=%d icon-target-index=%d", (void *)a0, (void *)a1, (unsigned)a2, g_held.load(), target_index(a1));
  return o_startPass(PASSTHRU);
}
static uint64_t h_procReq(ARGS) {
  g_stage = "procReq";
  if (allow(c_req, 200)) plog("PASS REQUEST actor=%p arg1=%d arg2=%d | icon-held=%d", (void *)a0, (int)a1, (int)a2, g_held.load());
  return o_procReq(PASSTHRU);
}
static uint64_t h_compTarget(ARGS) {
  g_stage = "compTarget";
  uint64_t r = o_compTarget(PASSTHRU);
  if (allow(c_comp, 300)) plog("PASS TARGET FROM COMMAND player=%p command=%d n=%d flag=%d -> %p (icon-target-index=%d) | icon-held=%d",
                               (void *)a0, (int)a1, (int)a2, (int)(uint8_t)a3, (void *)r, target_index(r), g_held.load());
  return r;
}

// ---------------------------------------------------------------- touch watching (never swallows anything)
static int32_t (*o_getEvent)(AInputQueue *, AInputEvent **) = nullptr;
static uint64_t g_lastMoveLog = 0;
static void touch_note(AInputEvent *e) {
  if (AInputEvent_getType(e) != AINPUT_EVENT_TYPE_MOTION) return;
  if ((AInputEvent_getSource(e) & AINPUT_SOURCE_TOUCHSCREEN) != AINPUT_SOURCE_TOUCHSCREEN) return;
  int32_t act = AMotionEvent_getAction(e);
  int a = act & AMOTION_EVENT_ACTION_MASK;
  int pi = (act & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
  size_t n = AMotionEvent_getPointerCount(e);
  uint64_t t = now_ms();
  bool down = (a == AMOTION_EVENT_ACTION_DOWN || a == AMOTION_EVENT_ACTION_POINTER_DOWN);
  bool up = (a == AMOTION_EVENT_ACTION_UP || a == AMOTION_EVENT_ACTION_POINTER_UP || a == AMOTION_EVENT_ACTION_CANCEL);
  size_t idx = (a == AMOTION_EVENT_ACTION_DOWN || a == AMOTION_EVENT_ACTION_UP) ? 0 : (size_t)pi;
  if (idx >= n) idx = 0;
  if (down) ring_push(AMotionEvent_getPointerId(e, idx), AMotionEvent_getX(e, idx), AMotionEvent_getY(e, idx));
  bool active = g_held.load() || (g_heldEnd && t - g_heldEnd < 1500);
  if (!active) return;
  if (down || up) {
    if (allow(c_touch, 1200)) plog("TOUCH %s id=%d x=%.0f y=%.0f (%zu fingers)", down ? "DOWN" : "UP  ", AMotionEvent_getPointerId(e, idx),
                                    AMotionEvent_getX(e, idx), AMotionEvent_getY(e, idx), n);
  } else if (a == AMOTION_EVENT_ACTION_MOVE && t - g_lastMoveLog >= 100) {
    g_lastMoveLog = t;
    char line[260]; int k = snprintf(line, sizeof line, "TOUCH move:");
    for (size_t i = 0; i < n && i < 4; i++) k += snprintf(line + k, sizeof line - k, " id%d(%.0f,%.0f)", AMotionEvent_getPointerId(e, i), AMotionEvent_getX(e, i), AMotionEvent_getY(e, i));
    if (allow(c_touch, 1200)) plog("%s", line);
  }
}
static int32_t h_getEvent(AInputQueue *q, AInputEvent **ev) {
  g_stage = "input";
  int32_t r = o_getEvent(q, ev);
  if (r >= 0 && ev && *ev) touch_note(*ev);
  return r;
}

// ---------------------------------------------------------------- GOT patching (chains with other mods' hooks)
struct DlCtx { const char *name; uintptr_t base; const ElfW(Phdr) *phdr; int phnum; };
static int dl_cb(struct dl_phdr_info *info, size_t, void *data) {
  DlCtx *c = (DlCtx *)data;
  if (info->dlpi_name && strstr(info->dlpi_name, c->name)) { c->base = info->dlpi_addr; c->phdr = info->dlpi_phdr; c->phnum = info->dlpi_phnum; return 1; }
  return 0;
}
static int patch_got(const char *lib, const char *sym, void *hook, void **origOut) {
  DlCtx c = {lib, 0, nullptr, 0};
  if (!dl_iterate_phdr(dl_cb, &c)) return 0;
  const ElfW(Dyn) *dyn = nullptr;
  for (int i = 0; i < c.phnum; i++) if (c.phdr[i].p_type == PT_DYNAMIC) dyn = (const ElfW(Dyn) *)(c.base + c.phdr[i].p_vaddr);
  if (!dyn) return 0;
  auto fix = [&](uintptr_t p) { return p >= c.base ? p : c.base + p; };
  uintptr_t jmprel = 0, rela = 0, symtab = 0, strtab = 0; size_t jmpsz = 0, relasz = 0;
  for (const ElfW(Dyn) *d = dyn; d->d_tag != DT_NULL; d++) {
    switch (d->d_tag) {
      case DT_JMPREL:   jmprel = fix(d->d_un.d_ptr); break;
      case DT_PLTRELSZ: jmpsz = d->d_un.d_val; break;
      case DT_RELA:     rela = fix(d->d_un.d_ptr); break;
      case DT_RELASZ:   relasz = d->d_un.d_val; break;
      case DT_SYMTAB:   symtab = fix(d->d_un.d_ptr); break;
      case DT_STRTAB:   strtab = fix(d->d_un.d_ptr); break;
    }
  }
  if (!symtab || !strtab) return 0;
  const long pg = sysconf(_SC_PAGESIZE);
  int patched = 0;
  struct Tbl { uintptr_t p; size_t sz; } tbls[2] = {{jmprel, jmpsz}, {rela, relasz}};
  for (auto &t : tbls) {
    if (!t.p) continue;
    const ElfW(Rela) *r = (const ElfW(Rela) *)t.p;
    for (size_t i = 0; i < t.sz / sizeof(ElfW(Rela)); i++) {
      unsigned type = (unsigned)(r[i].r_info & 0xffffffffu);
      unsigned si = (unsigned)(r[i].r_info >> 32);
      if (type != 1026 && type != 1025) continue;               // JUMP_SLOT, GLOB_DAT
      const ElfW(Sym) *sy = &((const ElfW(Sym) *)symtab)[si];
      if (strcmp((const char *)strtab + sy->st_name, sym) != 0) continue;
      void **slot = (void **)(c.base + r[i].r_offset);
      if (*slot == hook) continue;
      if (mprotect((void *)((uintptr_t)slot & ~(uintptr_t)(pg - 1)), pg, PROT_READ | PROT_WRITE) != 0) { plog("mprotect failed for %s", sym); continue; }
      if (!*origOut) *origOut = *slot;                          // keep whatever is there (maybe displayfx's hook)
      __atomic_store_n(slot, hook, __ATOMIC_RELEASE);
      patched++;
    }
  }
  return patched;
}

// ---------------------------------------------------------------- install
struct Hk { const char *sym; void *hook; void **orig; };
static void *installer(void *) {
  DlCtx probe = {GAME_LIB, 0, nullptr, 0};
  bool found = false;
  for (int i = 0; i < 6000 && !found; i++) { found = dl_iterate_phdr(dl_cb, &probe) != 0; if (!found) usleep(20 * 1000); }
  if (!found) { plog("game lib %s never appeared - nothing hooked", GAME_LIB); return nullptr; }
  void *h = dlopen(GAME_LIB, RTLD_NOW | RTLD_NOLOAD);
  if (!h) { plog("dlopen of the game lib failed: %s", dlerror()); return nullptr; }

  fn_playerIcon      = (IIFn)dlsym(h, "_Z23InputGame_GetPlayerIconi18AI_PLAYER_POSITION");
  fn_physFromLogical = (IIFn)dlsym(h, "_Z51Input_PhysicalDigitalButtonFromLogicalDigitalButtoni28INPUT_LOGICAL_DIGITAL_BUTTON");
  plog("helper symbols: GetPlayerIcon=%s, PhysicalFromLogical=%s", fn_playerIcon ? "found" : "MISSING", fn_physFromLogical ? "found" : "MISSING");

  const Hk list[] = {
    {"_Z31InputGame_GetIconPassButtonHeldi",                                          (void *)h_held,       (void **)&o_held},
    {"_Z34InputGame_GetIconPassButtonPressedi",                                       (void *)h_pressed,    (void **)&o_pressed},
    {"_Z32Input_IsLogicalDigitalButtonHeldi28INPUT_LOGICAL_DIGITAL_BUTTON",           (void *)h_lbHeld,     (void **)&o_lbHeld},
    {"_Z35Input_IsLogicalDigitalButtonPressedi28INPUT_LOGICAL_DIGITAL_BUTTON",        (void *)h_lbPressed,  (void **)&o_lbPressed},
    {"_Z36Input_IsLogicalDigitalButtonReleasedi28INPUT_LOGICAL_DIGITAL_BUTTON",       (void *)h_lbReleased, (void **)&o_lbReleased},
    {"_Z34PlayerIconManager_DrawPlayPassIconP12AI_NBA_ACTORS0_j",                     (void *)h_drawIcon,   (void **)&o_drawIcon},
    {"_Z13Mvs_StartPassP12AI_NBA_ACTORS0_j",                                          (void *)h_startPass,  (void **)&o_startPass},
    {"_Z22Mvs_ProcessPassRequestP12AI_NBA_ACTORii",                                   (void *)h_procReq,    (void **)&o_procReq},
    {"_Z32Mvs_ComputePassTargetFromCommandP9AI_PLAYER11CON_COMMANDi5_bool",           (void *)h_compTarget, (void **)&o_compTarget},
  };
  int ok = 0;
  for (const Hk &k : list) {
    void *p = dlsym(h, k.sym);
    if (!p) { plog("MISSING symbol %s", k.sym); continue; }
    g_stage = "hooking";
    A64HookFunction(p, k.hook, k.orig);
    plog("hooked %s at %p%s", k.sym, p, *k.orig ? "" : "  (original pointer missing!)");
    ok++;
  }
  int got = patch_got(GAME_LIB, "AInputQueue_getEvent", (void *)h_getEvent, (void **)&o_getEvent);
  plog("touch watcher (GOT slots patched): %d | game hooks installed: %d of %zu", got, ok, sizeof(list) / sizeof(list[0]));
  g_stage = "running";
  return nullptr;
}

__attribute__((constructor)) static void iconpass_init() {
  g_t0 = now_ms();
  init_paths();
  char md[PROP_VALUE_MAX] = "?", sdk[PROP_VALUE_MAX] = "?";
  __system_property_get("ro.product.model", md); __system_property_get("ro.build.version.sdk", sdk);
  plog("iconpass probe v0.1 loaded | device %s | android sdk %s | gameplay is NOT changed by this build", md, sdk);
  install_crash_note();
  pthread_t th; pthread_create(&th, nullptr, installer, nullptr); pthread_detach(th);
}
