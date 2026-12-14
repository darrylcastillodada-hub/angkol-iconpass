// iconpass - PROBE build v0.2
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
static const int LOG_CAP = 9000;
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
static Fn8 o_showing, o_pcShould, o_ptShould;
typedef uint64_t (*IIFn)(int, int);
static IIFn fn_playerIcon = nullptr, fn_physFromLogical = nullptr;
static std::atomic<int> c_btn{0}, c_draw{0}, c_start{0}, c_req{0}, c_comp{0}, c_icon{0}, c_held{0}, c_tEdge{0}, c_tMove{0};

// what v0.1 learned: while Pass is held the game calls Mvs_ComputePassTargetFromCommand every frame.
// So "pass-target mode" = that function is being called (a gap of 300 ms ends it).
static std::atomic<int> g_modeOn{0};
static std::atomic<int> g_iconHeld{0};          // InputGame_GetIconPassButtonHeld (v0.1: never true on this build)
static int g_modeN = 0, g_modeCalls = 0, g_nCt = 0;
static uint64_t g_lastComp = 0, g_modeT0 = 0, g_modeEnd = 0;
static uint64_t g_ct[8];                        // distinct targets the game returned in this hold, in order
static uint64_t g_lastRet = 0, g_lastCmd = ~0ull, g_lastN = ~0ull, g_lastFlag = ~0ull;
static void *g_drawT[8]; static int g_nDraw = 0;   // targets DrawPlayPassIcon was called for

static int ct_index(uint64_t p) { for (int i = 0; i < g_nCt; i++) if (g_ct[i] == p) return i; return -1; }
static int draw_index(uint64_t p) { for (int i = 0; i < g_nDraw; i++) if ((uint64_t)g_drawT[i] == p) return i; return -1; }
static const char *mode_tag() { return g_modeOn.load() ? "   [pass-target mode]" : ""; }

// recent touch-downs, so we can tell where a virtual button is when it fires
struct Down { int id; float x, y; uint64_t t; };
static Down g_ring[8]; static int g_ringN = 0;
static void ring_push(int id, float x, float y) { g_ring[g_ringN & 7] = {id, x, y, now_ms()}; g_ringN++; }
static void near_touch(const char *what) {
  uint64_t t = now_ms();
  for (int i = 0; i < 8 && i < g_ringN; i++) {
    const Down &d = g_ring[(g_ringN - 1 - i) & 7];
    if (t - d.t <= 500) plog("    %s: touch-down id=%d at x=%.0f y=%.0f (%llu ms earlier)", what, d.id, d.x, d.y, (unsigned long long)(t - d.t));
  }
}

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
static void mode_begin(uint64_t player, uint64_t t) {
  g_modeN++; g_modeT0 = t; g_modeCalls = 0; g_nCt = 0; g_nDraw = 0; g_lastRet = 0; g_lastCmd = g_lastN = g_lastFlag = ~0ull;
  plog("==== PASS-TARGET MODE begin #%d (player=%p)", g_modeN, (void *)player);
  near_touch("Pass button started by");
  if (g_modeN <= 2) probe_calls(0);
}
static void mode_end() {
  if (!g_modeOn.exchange(0)) return;
  g_modeEnd = now_ms();
  char line[240]; int n = snprintf(line, sizeof line, "targets returned (%d):", g_nCt);
  for (int i = 0; i < g_nCt && i < 8; i++) n += snprintf(line + n, sizeof line - n, " %p", (void *)g_ct[i]);
  plog("==== PASS-TARGET MODE end #%d after %llu ms, %d calls | %s", g_modeN, (unsigned long long)(g_lastComp - g_modeT0), g_modeCalls, line);
}
static void tick() { if (g_modeOn.load() && now_ms() - g_lastComp > 300) mode_end(); }

// ---------------------------------------------------------------- hooks on the game's functions
// small "log only when the value changes" table, keyed by (function, pointer)
struct Chg { uint64_t key; int val; };
static Chg g_chg[256];
static bool changed(int fn, uint64_t ptr, int val) {
  uint64_t key = ((uint64_t)fn << 56) | (ptr & 0x00ffffffffffffffull);
  uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 40) & 255;
  for (int i = 0; i < 256; i++) {
    Chg &c = g_chg[(h + i) & 255];
    if (c.key == key) { if (c.val == val) return false; c.val = val; return true; }
    if (c.key == 0) { c.key = key; c.val = val; return true; }
  }
  return false;
}

static uint64_t h_held(ARGS) {                  // InputGame_GetIconPassButtonHeld
  g_stage = "held";
  uint64_t r = o_held(PASSTHRU);
  int v = ((uint8_t)r) ? 1 : 0;
  if (g_iconHeld.exchange(v) != v && allow(c_held, 60)) plog("InputGame_GetIconPassButtonHeld(ctrl=%d) -> %d", (int)a0, v);
  return r;
}
static uint64_t h_pressed(ARGS) {               // InputGame_GetIconPassButtonPressed
  g_stage = "pressed";
  uint64_t r = o_pressed(PASSTHRU);
  if (((uint8_t)r) && allow(c_held, 60)) plog("InputGame_GetIconPassButtonPressed(ctrl=%d) -> 1", (int)a0);
  return r;
}

// logical digital buttons: log every real change, never the idle polling
static uint64_t g_edgeT[3][64];
static uint8_t g_heldSt[64];
static void note_btn(int fn, uint64_t ctrl, uint64_t btn, uint64_t r) {
  if (btn >= 64) return;
  int res = ((uint8_t)r) ? 1 : 0;
  uint64_t t = now_ms();
  if (fn == 0) {                                                   // Held: log changes only
    if (g_heldSt[btn] != res) {
      g_heldSt[btn] = (uint8_t)res;
      if (allow(c_btn, 1200)) { plog("BUTTON %d held -> %d%s", (int)btn, res, mode_tag()); if (res) near_touch("it"); }
    }
  } else if (res) {                                                // Pressed / Released edges
    if (t - g_edgeT[fn][btn] < 40) return;
    g_edgeT[fn][btn] = t;
    if (allow(c_btn, 1200)) { plog("BUTTON %d %s%s", (int)btn, fn == 1 ? "PRESSED " : "RELEASED", mode_tag()); if (fn == 1) near_touch("it"); }
  }
}
static uint64_t h_lbHeld(ARGS)     { g_stage = "lbHeld";     uint64_t r = o_lbHeld(PASSTHRU);     note_btn(0, a0, a1, r); tick(); return r; }
static uint64_t h_lbPressed(ARGS)  { g_stage = "lbPressed";  uint64_t r = o_lbPressed(PASSTHRU);  note_btn(1, a0, a1, r); return r; }
static uint64_t h_lbReleased(ARGS) { g_stage = "lbReleased"; uint64_t r = o_lbReleased(PASSTHRU); note_btn(2, a0, a1, r); return r; }

// icon visibility: which actors get a pass icon, and when
static uint64_t h_showing(ARGS) {               // Bhv_IsPlayerShowingPassIcons(AI_PLAYER*)
  g_stage = "showing";
  uint64_t r = o_showing(PASSTHRU);
  int v = ((uint8_t)r) ? 1 : 0;
  if (changed(1, a0, v) && allow(c_icon, 600)) plog("ICONS Bhv_IsPlayerShowingPassIcons(player=%p) -> %d%s", (void *)a0, v, mode_tag());
  return r;
}
static uint64_t h_pcShould(ARGS) {              // PASS_ICON_COMPONENT::ShouldShow(this, actor)
  g_stage = "pcShould";
  uint64_t r = o_pcShould(PASSTHRU);
  int v = ((uint8_t)r) ? 1 : 0;
  if (changed(2, a1, v) && allow(c_icon, 600)) plog("ICONS PASS_ICON_COMPONENT::ShouldShow(actor=%p) -> %d%s", (void *)a1, v, mode_tag());
  return r;
}
static uint64_t h_ptShould(ARGS) {              // PASS_ICON_TEAM_STATE::ShouldShow(this, actor)
  g_stage = "ptShould";
  uint64_t r = o_ptShould(PASSTHRU);
  int v = ((uint8_t)r) ? 1 : 0;
  if (changed(3, a1, v) && allow(c_icon, 600)) plog("ICONS PASS_ICON_TEAM_STATE::ShouldShow(actor=%p) -> %d%s", (void *)a1, v, mode_tag());
  return r;
}
static uint64_t h_drawIcon(ARGS) {              // PlayerIconManager_DrawPlayPassIcon(passer, target, arg)
  g_stage = "drawIcon";
  if (draw_index(a1) < 0 && g_nDraw < 8) {
    int i = g_nDraw++; g_drawT[i] = (void *)a1;
    if (allow(c_draw, 200)) plog("ICON DRAWN #%d: target actor=%p (passer=%p, extra arg=%u)%s", i, (void *)a1, (void *)a0, (unsigned)a2, mode_tag());
  }
  return o_drawIcon(PASSTHRU);
}

// the passes themselves
static uint64_t h_startPass(ARGS) {
  g_stage = "startPass";
  if (allow(c_start, 300)) plog("PASS START   from=%p to=%p type=%u | hold-target-#=%d drawn-icon-#=%d%s", (void *)a0, (void *)a1, (unsigned)a2, ct_index(a1), draw_index(a1), mode_tag());
  return o_startPass(PASSTHRU);
}
static uint64_t h_procReq(ARGS) {
  g_stage = "procReq";
  if (allow(c_req, 300)) plog("PASS REQUEST actor=%p arg1=%d arg2=%d%s", (void *)a0, (int)a1, (int)a2, mode_tag());
  return o_procReq(PASSTHRU);
}
static uint64_t h_compTarget(ARGS) {            // Mvs_ComputePassTargetFromCommand(player, command, n, flag) -> target
  g_stage = "compTarget";
  uint64_t r = o_compTarget(PASSTHRU);
  uint64_t t = now_ms();
  if (g_modeOn.load() && t - g_lastComp > 300) mode_end();
  if (!g_modeOn.load() && !g_modeOn.exchange(1)) mode_begin(a0, t);
  g_lastComp = t; g_modeCalls++;
  int idx = ct_index(r);
  if (idx < 0 && g_nCt < 8) { idx = g_nCt; g_ct[g_nCt++] = r; }
  uint64_t cmd = (uint64_t)(int)a1, n = (uint64_t)(int)a2, fl = (uint8_t)a3;
  if (r != g_lastRet || cmd != g_lastCmd || n != g_lastN || fl != g_lastFlag) {     // log only when something changes
    g_lastRet = r; g_lastCmd = cmd; g_lastN = n; g_lastFlag = fl;
    if (allow(c_comp, 500)) plog("TARGET player=%p command=%d n=%d flag=%d -> %p (target #%d of this hold, +%llu ms)", (void *)a0, (int)a1, (int)a2, (int)fl,
                                 (void *)r, idx, (unsigned long long)(t - g_modeT0));
  }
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
  tick();
  bool down = (a == AMOTION_EVENT_ACTION_DOWN || a == AMOTION_EVENT_ACTION_POINTER_DOWN);
  bool up = (a == AMOTION_EVENT_ACTION_UP || a == AMOTION_EVENT_ACTION_POINTER_UP || a == AMOTION_EVENT_ACTION_CANCEL);
  size_t idx = (a == AMOTION_EVENT_ACTION_DOWN || a == AMOTION_EVENT_ACTION_UP) ? 0 : (size_t)pi;
  if (idx >= n) idx = 0;
  if (down) ring_push(AMotionEvent_getPointerId(e, idx), AMotionEvent_getX(e, idx), AMotionEvent_getY(e, idx));
  bool active = g_modeOn.load() || (g_modeEnd && t - g_modeEnd < 1500);
  if (down || up) {                                                 // every touch edge is logged (this is how we learn the button positions)
    if (allow(c_tEdge, 700)) plog("TOUCH %s id=%d x=%.0f y=%.0f (%zu fingers)%s", down ? "DOWN" : "UP  ", AMotionEvent_getPointerId(e, idx),
                                  AMotionEvent_getX(e, idx), AMotionEvent_getY(e, idx), n, mode_tag());
  } else if (active && a == AMOTION_EVENT_ACTION_MOVE && t - g_lastMoveLog >= 100) {
    g_lastMoveLog = t;
    char line[260]; int k = snprintf(line, sizeof line, "TOUCH move:");
    for (size_t i = 0; i < n && i < 4; i++) k += snprintf(line + k, sizeof line - k, " id%d(%.0f,%.0f)", AMotionEvent_getPointerId(e, i), AMotionEvent_getX(e, i), AMotionEvent_getY(e, i));
    if (allow(c_tMove, 900)) plog("%s%s", line, mode_tag());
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
    {"_Z28Bhv_IsPlayerShowingPassIconsP9AI_PLAYER",                                   (void *)h_showing,    (void **)&o_showing},
    {"_ZN19PASS_ICON_COMPONENT10ShouldShowEP12AI_NBA_ACTOR",                          (void *)h_pcShould,   (void **)&o_pcShould},
    {"_ZN20PASS_ICON_TEAM_STATE10ShouldShowEP12AI_NBA_ACTOR",                         (void *)h_ptShould,   (void **)&o_ptShould},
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
  plog("iconpass probe v0.2 loaded | device %s | android sdk %s | gameplay is NOT changed by this build", md, sdk);
  install_crash_note();
  pthread_t th; pthread_create(&th, nullptr, installer, nullptr); pthread_detach(th);
}
