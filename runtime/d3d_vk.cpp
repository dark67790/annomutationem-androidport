// Direct3D 11 carried out by DXVK (Vulkan). Replaces d3d.cpp, d3d_draw.cpp, dxbc.cpp and upscale.cpp in libmain_dxvk.so.
// Device objects are DXVK's own, behind a wrapper the game can call. DXGI is ours, as in d3d.cpp; only the screen uses DXVK's.
#include "rt.h"
#include <android/native_window.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <dirent.h>
#include <unistd.h>
#include <cstdlib>
#include <dlfcn.h>
#include <mutex>
#include <thread>

ANativeWindow* host_window(u32& gen);  // host_android.cpp
extern std::string g_cacheDir;  // os_android.cpp
extern std::atomic<int> g_frames, g_hz; int game_fps(); void os_busy(int);
std::atomic<float> g_gameFps{0}, g_gameMs{0}, g_msGame{0}, g_msDraw{0}, g_msGpu{0};
std::atomic<int> g_far{0};  // draw distance is not handled here yet
static std::atomic<int> g_gamma{100}, g_hdr{1};
void up_set(int) {} void gfx_list() {}  // the upscaler has no effect in this game
void up_adjust(int gamma, int hdr) { g_gamma = std::max(50, std::min(250, gamma)); g_hdr = hdr ? 1 : 0; rlog("gamma %d, hdr %d", (int)g_gamma, (int)g_hdr); }

// Linked directly (not dlopen), so that DXVK finds our hook (android/vk_driver.cpp) when the libraries are loaded together
extern "C" u32 D3D11CreateDevice(void*, u32, void*, u32, const u32*, u32, u32, void**, u32*, void**);

// DXVK 1.9.2 (libhp_dxvk_192) takes the window through its own table of functions, not the HWND: [0] version, [2] set the window.
// Weak, as other DXVK builds have no such table.
extern "C" __attribute__((weak)) void* const* hp_dxvk_get_backend();

// DXVK 2.7.1 (from the Shadow of the Tomb Raider port) is handed Vulkan's entry point and a table of window functions, version 1.
void* driverEntry();  // vk_driver.cpp
static ANativeWindow* g_win;  // the window DXVK draws to; we hold a reference
struct SottrHost {
  u32 version, reserved; void* f08; void (*log)(const char*); ANativeWindow* (*window)(); void* (*monitor)(); void* f28;
  void (*size)(int*, int*); void (*client)(int*, int*); int (*resize)(int, int); int (*mode)(void*, int*, int*); void* optional[5];
};
static_assert(sizeof(SottrHost) == 120, "the size DXVK copies");
static void windowSize(int* w, int* h) { if (g_win) { *w = ANativeWindow_getWidth(g_win); *h = ANativeWindow_getHeight(g_win); } }
static void registerHost() {
  static const SottrHost host{1, 0, nullptr, [](const char* s) { rlog("%s", s); }, [] { return g_win; }, [] { return (void*)1; }, nullptr,
    windowSize, windowSize, [](int, int) { return 1; }, [](void*, int* w, int* h) { windowSize(w, h); return 1; }, {}};
  void* entry = driverEntry();
  for (const char* lib : {"libdxvk_dxgi.so", "libdxvk_d3d11.so"}) {  // each has its own copy
    void* h = dlopen(lib, RTLD_NOW);
    auto setEntry = h ? (void (*)(void*))dlsym(h, "sottr_dxvk_set_instance_proc_addr") : nullptr;
    auto setHost = h ? (void (*)(const SottrHost*))dlsym(h, "sottr_dxvk_register_host") : nullptr;
    if (setEntry) setEntry(entry);
    if (setHost) setHost(&host);
    if (!setEntry || !setHost) rlog("%s has no host functions", lib);
  }
}

enum { K_DEV, K_CTX, K_BUF, K_TEX, K_VIEW, K_STATE, K_CHILD, K_QUERY, K_FAC, K_ADA, K_OUT, K_DXDEV, K_SWAP, K_N };
static u64* g_vt[K_N];
struct Obj { u64* vt; void* real; int kind; };  // the game holds a pointer to one of these
struct Guid { u32 a; u16 b, c; u8 d[8]; };
static std::mutex g_om; static std::unordered_map<void*, Obj*> g_objs;
static void *g_dev, *g_ctx, *g_back, *g_sc; static u64 g_devW, g_ctxW, g_wnd; static u32 g_bw = 1280, g_bh = 720, g_fmt = 28, g_scGen;
static Obj g_fac, g_ada, g_out, g_dxdev, g_swap;
static void *g_vs, *g_ps, *g_srv, *g_def; static int g_psKey = -1;  // the picture filter

static u64 wrap(void* real, int kind) {  // one wrapper per DXVK object, so that the same object always looks the same
  if (!real) return 0;
  std::lock_guard<std::mutex> l(g_om); Obj*& o = g_objs[real]; if (!o) o = new Obj; *o = {g_vt[kind], real, kind}; return (u64)o;
}
static void* un(u64 g) { return g ? ((Obj*)g)->real : nullptr; }
template <class T = u32, class... A> static T vc(void* o, int i, A... a) { return ((T (*)(void*, A...))(*(void***)o)[i])(o, a...); }
struct Arr { void* p[128]; void** d; Arr(const u64* a, u32 n) : d(a ? p : nullptr) { for (u32 i = 0; a && i < n && i < 128; i++) p[i] = un(a[i]); } };
template <class F> static u32 made(u64* out, int kind, F&& f) {  // out 0: the game only asks whether the arguments are right
  void* p = nullptr; u32 h = f(out ? &p : nullptr);
  if ((i32)h < 0) { static std::atomic<int> n{0}; if (n++ < 40) rlog("dxvk: an object of kind %d was refused: %08x", kind, h); }
  if (out) *out = wrap(p, kind);
  return h;
}
static void slot(int k, int i, Shim f) { g_vt[k][i] = thunk_new("d3d " + std::to_string(k) + ":" + std::to_string(i), std::move(f)); }
#define M(k, i, ...) slot(k, i, mk(+__VA_ARGS__))

// ---- IUnknown
static u32 query(u64 self, Guid* id, u64* out) {
  Obj* o = (Obj*)self; u32 a = id->a, dim = 0; u64 r = 0; bool dxgiDev = a == 0x54ec77fa || a == 0x77db970f;
  if (!a && id->d[0] == 0xC0) r = self;
  else switch (o->kind) {
    case K_DEV: r = a == 0xdb6f6ddb ? self : dxgiDev ? (u64)&g_dxdev : 0; break;
    case K_DXDEV: r = a == 0xdb6f6ddb ? g_devW : dxgiDev || a == 0xaec22fb8 ? self : 0; break;
    case K_CTX: if (a == 0xc0bfa96c) r = self; break;
    case K_FAC: if (a == 0x7b7166ec || a == 0x770aae78 || a == 0x50c83a1c || a == 0xaec22fb8) r = self; break;
    case K_ADA: if (a == 0x2411e7e1 || a == 0x29038f61) r = self; break;
    case K_OUT: if (a == 0xae02eedb) r = self; break;
    case K_SWAP: if (a == 0x310d36a0) r = self; break;
    case K_BUF: if (a == 0xdc8e63f3 || a == 0x48570b85) r = self; break;
    case K_TEX: vc<void>(o->real, 7, &dim); if (a == 0xdc8e63f3 || a == (dim == 4 ? 0x037e866eu : 0x6f15aaf2u)) r = self; break;
  }
  if (!r) { rlog("d3d: interface %08x of object kind %d is not offered", a, o->kind); *out = 0; return 0x80004002; }
  if (void* real = un(r)) vc(real, 1);
  *out = r; return 0;
}
static u32 addRef(u64 g) { void* r = un(g); return r ? vc(r, 1) : 1; }
static u32 release(u64 g) { void* r = un(g); return r ? vc(r, 2) : 1; }  // device and context stay: we keep a reference of our own

// ---- device: what creates things
template <int I, int K> static void create1() { M(K_DEV, I, [](u64, void* d, u64* o) { return made(o, K, [&](void** p) { return vc(g_dev, I, d, p); }); }); }
template <int I, int K> static void create2() { M(K_DEV, I, [](u64, void* d, void* s, u64* o) { return made(o, K, [&](void** p) { return vc(g_dev, I, d, s, p); }); }); }
template <int I> static void view() { M(K_DEV, I, [](u64, u64 r, void* d, u64* o) { return made(o, K_VIEW, [&](void** p) { return vc(g_dev, I, un(r), d, p); }); }); }
template <int I> static void shader() { M(K_DEV, I, [](u64, void* c, u64 n, u64, u64* o) { return made(o, K_CHILD, [&](void** p) { return vc(g_dev, I, c, n, (void*)nullptr, p); }); }); }
template <int I> static void devGet() { M(K_DEV, I, [](u64) { return vc(g_dev, I); }); }
static void buildDevice() {
  create2<3, K_BUF>(); create2<4, K_TEX>(); create2<5, K_TEX>(); create2<6, K_TEX>();
  view<7>(); view<8>(); view<9>(); view<10>();
  M(K_DEV, 11, [](u64, void* e, u32 n, void* c, u64 len, u64* o) { return made(o, K_CHILD, [&](void** p) { return vc(g_dev, 11, e, n, c, len, p); }); });
  shader<12>(); shader<13>(); shader<15>(); shader<16>(); shader<17>(); shader<18>();
  create1<20, K_STATE>(); create1<21, K_STATE>(); create1<22, K_STATE>(); create1<23, K_STATE>(); create1<24, K_QUERY>();
  M(K_DEV, 27, [](u64, u32, u64* o) -> u32 { if (o) *o = 0; return 0x80004005; });  // no deferred contexts, as before
  M(K_DEV, 29, [](u64, u32 f, u32* s) { return vc(g_dev, 29, f, s); });
  M(K_DEV, 30, [](u64, u32 f, u32 n, u32* q) { return vc(g_dev, 30, f, n, q); });
  M(K_DEV, 33, [](u64, u32 f, void* d, u32 n) { return vc(g_dev, 33, f, d, n); });
  M(K_DEV, 34, [](u64, void*, u32* n, void*) -> u32 { if (n) *n = 0; return 0x887A0002; });
  M(K_DEV, 35, [](u64) -> u32 { return 0; }); M(K_DEV, 36, [](u64) -> u32 { return 0; }); M(K_DEV, 41, [](u64) -> u32 { return 0; });
  devGet<37>(); devGet<38>(); devGet<39>(); devGet<42>();
  M(K_DEV, 40, [](u64, u64* o) { vc(g_ctx, 1); *o = g_ctxW; });
}

// ---- what all objects of the device share
template <int K> static void child() {
  M(K, 3, [](u64, u64* o) { vc(g_dev, 1); *o = g_devW; });
  M(K, 4, [](u64, void*, u32* n, void*) -> u32 { if (n) *n = 0; return 0x887A0002; });
  M(K, 5, [](u64) -> u32 { return 0; }); M(K, 6, [](u64) -> u32 { return 0; });
}
template <int K> static void resource() {
  M(K, 7, [](u64 s, u32* t) { vc<void>(un(s), 7, t); }); M(K, 8, [](u64 s, u32 p) { vc<void>(un(s), 8, p); });
  M(K, 9, [](u64 s) { return vc(un(s), 9); }); M(K, 10, [](u64 s, void* d) { vc<void>(un(s), 10, d); });
}
static void buildObjects() {
  child<K_CTX>(); child<K_BUF>(); child<K_TEX>(); child<K_VIEW>(); child<K_STATE>(); child<K_CHILD>(); child<K_QUERY>();
  resource<K_BUF>(); resource<K_TEX>();
  M(K_VIEW, 7, [](u64 s, u64* o) { void* r = nullptr; vc<void>(un(s), 7, &r); u32 dim = 0; if (r) vc<void>(r, 7, &dim); *o = wrap(r, dim == 1 ? K_BUF : K_TEX); });
  M(K_VIEW, 8, [](u64 s, void* d) { vc<void>(un(s), 8, d); });
  M(K_STATE, 7, [](u64 s, void* d) { vc<void>(un(s), 7, d); });
  M(K_QUERY, 7, [](u64 s) { return vc(un(s), 7); }); M(K_QUERY, 8, [](u64 s, void* d) { vc<void>(un(s), 8, d); });
}

// ---- immediate context
template <int I> static void binds() { M(K_CTX, I, [](u64, u32 s, u32 n, u64* a) { Arr r(a, n); vc<void>(g_ctx, I, s, n, r.d); }); }
template <int I> static void stage() { M(K_CTX, I, [](u64, u64 s) { vc<void>(g_ctx, I, un(s), (void*)nullptr, 0u); }); }
template <int I> static void one() { M(K_CTX, I, [](u64, u64 x) { vc<void>(g_ctx, I, un(x)); }); }
template <int I> static void indirect() { M(K_CTX, I, [](u64, u64 b, u32 off) { vc<void>(g_ctx, I, un(b), off); }); }
template <int I> static void clearV() { M(K_CTX, I, [](u64, u64 v, void* c) { vc<void>(g_ctx, I, un(v), c); }); }
template <int I> static void plain() { M(K_CTX, I, [](u64) { vc<void>(g_ctx, I); }); }
static void buildContext() {
  binds<7>(); binds<8>(); binds<10>(); binds<16>(); binds<22>(); binds<25>(); binds<26>(); binds<31>(); binds<32>();
  binds<59>(); binds<61>(); binds<62>(); binds<63>(); binds<65>(); binds<66>(); binds<67>(); binds<70>(); binds<71>();
  stage<9>(); stage<11>(); stage<23>(); stage<60>(); stage<64>(); stage<69>();
  one<17>(); one<27>(); one<28>(); one<43>(); one<54>();
  indirect<39>(); indirect<40>(); indirect<42>(); clearV<50>(); clearV<51>(); clearV<52>(); plain<38>(); plain<110>(); plain<111>();
  M(K_CTX, 12, [](u64, u32 n, u32 f, i32 b) { vc<void>(g_ctx, 12, n, f, b); });
  M(K_CTX, 13, [](u64, u32 n, u32 f) { vc<void>(g_ctx, 13, n, f); });
  M(K_CTX, 14, [](u64, u64 r, u32 sub, u32 type, u32 fl, void* m) { return vc(g_ctx, 14, un(r), sub, type, fl, m); });
  M(K_CTX, 15, [](u64, u64 r, u32 sub) { vc<void>(g_ctx, 15, un(r), sub); });
  M(K_CTX, 18, [](u64, u32 s, u32 n, u64* b, u32* st, u32* of) { Arr r(b, n); vc<void>(g_ctx, 18, s, n, r.d, st, of); });
  M(K_CTX, 19, [](u64, u64 b, u32 f, u32 o) { vc<void>(g_ctx, 19, un(b), f, o); });
  M(K_CTX, 20, [](u64, u32 n, u32 i, u32 f, i32 b, u32 s) { vc<void>(g_ctx, 20, n, i, f, b, s); });
  M(K_CTX, 21, [](u64, u32 n, u32 i, u32 f, u32 s) { vc<void>(g_ctx, 21, n, i, f, s); });
  M(K_CTX, 24, [](u64, u32 t) { vc<void>(g_ctx, 24, t); });
  M(K_CTX, 29, [](u64, u64 q, void* p, u32 n, u32 fl) { return vc(g_ctx, 29, un(q), p, n, fl); });
  M(K_CTX, 30, [](u64, u64 p, u32 v) { vc<void>(g_ctx, 30, un(p), v); });
  M(K_CTX, 33, [](u64, u32 n, u64* r, u64 d) { Arr a(r, n); vc<void>(g_ctx, 33, n, a.d, un(d)); });
  M(K_CTX, 34, [](u64, u32 n, u64* r, u64 d, u32 s, u32 c, u64* u, u32* counts) {
    const u32 KEEP = ~0u; Arr a(n == KEEP ? nullptr : r, n), b(c == KEEP ? nullptr : u, c); vc<void>(g_ctx, 34, n, a.d, un(d), s, c, b.d, counts); });
  M(K_CTX, 35, [](u64, u64 s, float* f, u32 m) { vc<void>(g_ctx, 35, un(s), f, m); });
  M(K_CTX, 36, [](u64, u64 s, u32 r) { vc<void>(g_ctx, 36, un(s), r); });
  M(K_CTX, 37, [](u64, u32 n, u64* b, u32* of) { Arr r(b, n); vc<void>(g_ctx, 37, n, r.d, of); });
  M(K_CTX, 41, [](u64, u32 x, u32 y, u32 z) { vc<void>(g_ctx, 41, x, y, z); });
  M(K_CTX, 44, [](u64, u32 n, void* v) { vc<void>(g_ctx, 44, n, v); });
  M(K_CTX, 45, [](u64, u32 n, void* v) { vc<void>(g_ctx, 45, n, v); });
  M(K_CTX, 46, [](u64, u64 d, u32 ds, u32 x, u32 y, u32 z, u64 s, u32 ss, void* box) { vc<void>(g_ctx, 46, un(d), ds, x, y, z, un(s), ss, box); });
  M(K_CTX, 47, [](u64, u64 d, u64 s) { vc<void>(g_ctx, 47, un(d), un(s)); });
  M(K_CTX, 48, [](u64, u64 d, u32 sub, void* box, void* data, u32 rp, u32 dp) { vc<void>(g_ctx, 48, un(d), sub, box, data, rp, dp); });
  M(K_CTX, 49, [](u64, u64 b, u32 off, u64 v) { vc<void>(g_ctx, 49, un(b), off, un(v)); });
  M(K_CTX, 53, [](u64, u64 v, u32 fl, float depth, u32 st) { vc<void>(g_ctx, 53, un(v), fl, depth, (u8)st); });
  M(K_CTX, 55, [](u64, u64 r, float lod) { vc<void>(g_ctx, 55, un(r), lod); });
  M(K_CTX, 57, [](u64, u64 d, u32 ds, u64 s, u32 ss, u32 f) { vc<void>(g_ctx, 57, un(d), ds, un(s), ss, f); });
  M(K_CTX, 68, [](u64, u32 s, u32 n, u64* v, u32* counts) { Arr r(v, n); vc<void>(g_ctx, 68, s, n, r.d, counts); });
  M(K_CTX, 112, [](u64) { return vc(g_ctx, 112); }); M(K_CTX, 113, [](u64) { return vc(g_ctx, 113); });
}

// ---- screen. The game draws into a texture of ours, copied to DXVK's swap chain at present, so that the window may come and go (folding, app switching).
static void backBuffer(u32 w, u32 h, u32 fmt) {
  if (w) g_bw = w; if (h) g_bh = h; if (fmt) g_fmt = fmt;
  if (g_srv) vc(g_srv, 2);
  g_srv = nullptr; if (g_back) vc(g_back, 2);
  g_back = nullptr; u32 d[11] = {g_bw, g_bh, 1, 1, g_fmt, 1, 0, 0, 0x28, 0, 0};
  u32 r = vc(g_dev, 5, d, (void*)nullptr, &g_back); rlog("back buffer %ux%u format %u: %08x", g_bw, g_bh, g_fmt, r);
  g_scGen = 0;
}
static void realSwap() {
  u32 gen; ANativeWindow* w = host_window(gen);  // waits while the game is in the background
  if (!g_sc || gen != g_scGen) {
    if (g_sc) { vc(g_sc, 2); g_sc = nullptr; vc<void>(g_ctx, 111); }
    if (g_win) ANativeWindow_release(g_win);
    ANativeWindow_acquire(w); g_win = w;
    static const Guid DEV{0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}}, ADA{0x2411e7e1, 0x12ac, 0x4ccf, {0xbd, 0x14, 0x97, 0x98, 0xe8, 0x53, 0x4d, 0xc0}},
      FAC2{0x50c83a1c, 0xe072, 0x4c48, {0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0}};
    void* hwnd = w;
    if (hp_dxvk_get_backend) {  // hand over the window; what comes back is the handle that build expects
      hwnd = (void*)((u64 (*)(ANativeWindow*))hp_dxvk_get_backend()[2])(w);
      rlog("dxvk %s: window handle %llx", (const char*)hp_dxvk_get_backend()[0], (unsigned long long)hwnd);
    }
    void *dd = nullptr, *ad = nullptr, *fa = nullptr;
    vc(g_dev, 0, &DEV, &dd); if (dd) vc(dd, 6, &ADA, &ad); if (ad) vc(ad, 6, &FAC2, &fa);
    u32 fmt = g_fmt == 29 ? 28 : g_fmt == 91 ? 87 : g_fmt, d[12] = {g_bw, g_bh, fmt, 0, 1, 0, 0x20, 3, 0, 4, 0, 0};  // DXGI_SWAP_CHAIN_DESC1
    u32 h = fa ? vc(fa, 15, g_dev, hwnd, d, (void*)nullptr, (void*)nullptr, &g_sc) : 0x80004005;
    static int said; if (said < 8 || !h) { said++; rlog("dxvk swap chain: %08x", h); }
    for (void* p : {fa, ad, dd}) if (p) vc(p, 2);
    g_scGen = gen;
  }
  ANativeWindow_release(w);
}
// ---- Gamma, and the plain look for "HDR off": the same sums as upscale.cpp, as a full-screen pass.
// There is no shader compiler in the app, so the two small shaders are assembled here (shader model 5).
using Tok = std::vector<u32>;
static u32 bits(float f) { u32 u; memcpy(&u, &f, 4); return u; }
static void add(Tok& t, std::initializer_list<u32> v) { t.insert(t.end(), v); }
static void imm(Tok& t, float x, float y, float z, float w = 0) { add(t, {0x4002, bits(x), bits(y), bits(z), bits(w)}); }
static Tok sig(const char* name, u32 sys, u32 type, u32 masks) { Tok t = {1, 8, 32, 0, sys, type, 0, masks, 0, 0, 0, 0}; memcpy(&t[8], name, strlen(name)); return t; }
static Tok container(u32 version, const Tok& in, const Tok& out, const Tok& code) {
  Tok body = {version, (u32)code.size() + 2}; body.insert(body.end(), code.begin(), code.end());
  Tok d = {0x43425844, 0, 0, 0, 0, 1, 0, 3, 0, 0, 0};  // "DXBC", no checksum, size, three chunks
  const Tok* c[3] = {&in, &out, &body}; const u32 tag[3] = {0x4E475349, 0x4E47534F, 0x58454853};  // ISGN OSGN SHEX
  for (int i = 0; i < 3; i++) { d[8 + i] = (u32)d.size() * 4; add(d, {tag[i], (u32)c[i]->size() * 4}); d.insert(d.end(), c[i]->begin(), c[i]->end()); }
  d[6] = (u32)d.size() * 4; return d;
}
static Tok vertexShader() {  // one clockwise triangle over the whole screen
  Tok t = {0x0100086a, 0x04000060, 0x00101012, 0, 6, 0x04000067, 0x001020f2, 0, 1, 0x02000068, 1};
  add(t, {0x0a000020, 0x00100032, 0, 0x00101006, 0, 0x4002, 2, 1, 0, 0});  // ieq r0.xy, v0.xxxx, l(2, 1)
  add(t, {0x0f000037, 0x00102032, 0, 0x00100046, 0}); imm(t, 3, 3, 0); imm(t, -1, -1, 0);  // movc o0.xy
  add(t, {0x08000036, 0x001020c2, 0}); imm(t, 0, 0, 0, 1); add(t, {0x0100003e});
  return container(0x00010050, sig("SV_VertexID", 6, 1, 0x0101), sig("SV_Position", 1, 3, 0x000f), t);
}
static Tok pixelShader(float power, bool plain) {
  Tok t = {0x0100086a, 0x04001858, 0x00107000, 0, 0x5555, 0x04002064, 0x00101032, 0, 1, 0x03000065, 0x001020f2, 0, 0x02000068, 2};
  add(t, {0x0500001b, 0x00100032, 1, 0x00101046, 0, 0x08000036, 0x001000c2, 1}); imm(t, 0, 0, 0);  // r1 = pixel position
  add(t, {0x0700002d, 0x001000f2, 0, 0x00100e46, 1, 0x00107e46, 0});  // ld r0, r1, t0
  auto unary = [&](u32 op) { add(t, {op, 0x00100072, 0, 0x00100246, 0}); };
  auto with = [&](u32 op, float v) { unary(op); imm(t, v, v, v); };
  auto power_ = [&](float p) { with(0x0a000034, 1e-6f); unary(0x0500002f); with(0x0a000038, p); unary(0x05000019); };  // max, log, mul, exp
  auto oneMinus = [&] { unary(0x0f000032); imm(t, -1, -1, -1); imm(t, 1, 1, 1); };  // mad
  power_(power); with(0x0a000033, 1);  // min
  if (plain) {
    oneMinus(); power_(1.45f); oneMinus();
    add(t, {0x0a000010, 0x00100012, 1, 0x00100246, 0}); imm(t, 0.2126f, 0.7152f, 0.0722f);  // dp3: brightness
    add(t, {0x0a000038, 0x00100012, 1, 0x00100006, 1}); imm(t, 0.15f, 0.15f, 0.15f);
    add(t, {0x0c000032, 0x00100072, 0, 0x00100246, 0}); imm(t, 0.85f, 0.85f, 0.85f); add(t, {0x00100006, 1});  // a little less colour
  }
  add(t, {0x05000036, 0x00102072, 0, 0x00100246, 0, 0x05000036, 0x00102082, 0, 0x4001, bits(1), 0x0100003e});
  return container(0x00000050, sig("SV_Position", 1, 3, 0x030f), sig("SV_Target", 0, 3, 0x000f), t);
}
static bool filtered(void* bb) {  // false: nothing to do (or it failed), copy the picture as it is
  int gam = g_gamma, hdr = g_hdr, key = gam * 2 + hdr;
  // Always needed: the OpenGL renderer shows the screen through one sRGB decode, and its look (gamma 1.00) is the one wanted here.
  // Gamma 2.20 cancels that and shows the picture as the game wrote it.
  if (!g_def) vc(g_dev, 27, 0u, &g_def);  // a deferred context, so that the game's own state is left alone
  if (!g_vs) { Tok d = vertexShader(); vc(g_dev, 12, d.data(), (u64)d.size() * 4, (void*)nullptr, &g_vs); }
  if (key != g_psKey) {
    if (g_ps) vc(g_ps, 2);
    g_ps = nullptr; g_psKey = key; Tok d = pixelShader(220.f / gam, !hdr);
    u32 h = vc(g_dev, 15, d.data(), (u64)d.size() * 4, (void*)nullptr, &g_ps); rlog("picture filter, gamma %d hdr %d: %08x", gam, hdr, h);
  }
  if (!g_srv) vc(g_dev, 7, g_back, (void*)nullptr, &g_srv);
  void* rtv = nullptr; vc(g_dev, 9, bb, (void*)nullptr, &rtv);
  void* list = nullptr;
  if (g_def && g_vs && g_ps && g_srv && rtv) {
    float vp[6] = {0, 0, (float)g_bw, (float)g_bh, 0, 1};
    vc<void>(g_def, 33, 1u, &rtv, (void*)nullptr); vc<void>(g_def, 44, 1u, vp); vc<void>(g_def, 24, 4u);
    vc<void>(g_def, 11, g_vs, (void*)nullptr, 0u); vc<void>(g_def, 9, g_ps, (void*)nullptr, 0u); vc<void>(g_def, 8, 0u, 1u, &g_srv); vc<void>(g_def, 13, 3u, 0u);
    vc(g_def, 114, 0, &list);
  }
  static bool told; if (!told) { told = true; rlog("picture filter %s", list ? "drawing" : "FAILED, showing the picture as it is"); }
  if (list) { vc<void>(g_ctx, 58, list, 1); vc(list, 2); }
  if (rtv) vc(rtv, 2);
  return list != nullptr;
}
// Every 10 s in log.txt: the frame rate and the busiest threads (100% = one whole core)
static void report() {
  static std::unordered_map<int, unsigned long> last; static auto t0 = std::chrono::steady_clock::now(); static int frames; frames++;
  double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); if (s < 10) return;
  std::vector<std::pair<int, std::string>> top;
  if (DIR* d = opendir("/proc/self/task")) {
    while (dirent* e = readdir(d)) {
      int tid = atoi(e->d_name); if (!tid) continue;
      char path[64], buf[512]; snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
      FILE* f = fopen(path, "r"); if (!f) continue;
      size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = 0;
      char *a = strchr(buf, '('), *b = strrchr(buf, ')'); if (!a || !b) continue;
      unsigned long user = 0, sys = 0; sscanf(b + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &user, &sys);
      auto was = last.find(tid);
      if (was != last.end()) top.push_back({(int)((user + sys - was->second) * 100.0 / sysconf(_SC_CLK_TCK) / s), std::string(a + 1, b) + (tid == gettid() ? " (draws)" : "")});
      last[tid] = user + sys;
    }
    closedir(d);
  }
  std::sort(top.rbegin(), top.rend());
  std::string line; for (size_t i = 0; i < top.size() && i < 5; i++) line += ", " + top[i].second + " " + std::to_string(top[i].first) + "%";
  if (!top.empty()) rlog("perf: %.1f fps%s", frames / s, line.c_str());
  frames = 0; t0 = std::chrono::steady_clock::now();
}
static void pace() {  // frame rate cap, and the numbers for the frame counter
  using C = std::chrono::steady_clock; static C::time_point next, t0 = C::now(), last = t0; static int n; static double worst;
  auto now = C::now(); int cap = game_fps();
  if (cap < g_hz) { auto step = std::chrono::nanoseconds(1000000000ll / cap); if (next < now - step) next = now; else std::this_thread::sleep_until(next); next += step; }
  now = C::now(); double ms = std::chrono::duration<double, std::milli>(now - last).count(); last = now; if (ms > worst) worst = ms; n++;
  double all = std::chrono::duration<double>(now - t0).count(); if (all >= 0.5) { g_gameFps = (float)(n / all); g_gameMs = (float)worst; n = 0; worst = 0; t0 = now; }
}
static u32 present(u64, u32, u32) {
  pace(); report(); os_busy(0); os_busy(1);  /* this thread is the drawing thread too: (1) sends the performance hints */ g_frames++; realSwap();
  if (!g_sc || !g_back) return 0;
  static const Guid TEX2D{0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
  void* bb = nullptr; vc(g_sc, 9, 0u, &TEX2D, &bb); if (!bb) return 0;
  if (!filtered(bb)) vc<void>(g_ctx, 47, bb, g_back);
  vc(bb, 2);
  u32 h = vc(g_sc, 8, 1u, 0u); if ((i32)h < 0) { rlog("dxvk present: %08x", h); g_scGen = 0; }
  return 0;
}

// ---- DXGI as the game sees it (same answers as d3d.cpp)
static u32 makeSwap(u32 w, u32 h, u32 fmt, u64 wnd, u64* out) { g_wnd = wnd; backBuffer(w, h, fmt); *out = (u64)&g_swap; return 0; }
static void adapterDesc(u8* d, bool one) {
  memset(d, 0, one ? 312 : 304); const char* n = "Vulkan (DXVK)"; for (int i = 0; n[i]; i++) ((u16*)d)[i] = n[i];
  u32* q = (u32*)(d + 256); q[0] = 0x5143; q[1] = 1; u64* m = (u64*)(d + 272); m[0] = 2048ull << 20; m[2] = 4096ull << 20; *(u32*)(d + 296) = 1;
}
static void buildDxgi() {
  for (int k : {K_FAC, K_ADA, K_OUT, K_DXDEV, K_SWAP}) {
    M(k, 3, [](u64) -> u32 { return 0; }); M(k, 4, [](u64) -> u32 { return 0; }); M(k, 5, [](u64, void*, u32* z, void*) -> u32 { if (z) *z = 0; return 0x887A0002; });
    M(k, 6, [](u64 t, void*, u64* o) -> u32 { int q = ((Obj*)t)->kind; *o = (u64)(q == K_ADA || q == K_SWAP ? &g_fac : &g_ada); return 0; });
  }
  for (int i : {7, 12}) M(K_FAC, i, [](u64, u32 n, u64* o) -> u32 { *o = n ? 0 : (u64)&g_ada; return n ? 0x887A0002 : 0; });
  M(K_FAC, 8, [](u64) -> u32 { return 0; }); M(K_FAC, 9, [](u64, u64* w) -> u32 { *w = g_wnd; return 0; }); M(K_FAC, 13, [](u64) -> u32 { return 1; }); M(K_FAC, 14, [](u64) -> u32 { return 0; });
  M(K_FAC, 10, [](u64, u64, u32* d, u64* o) -> u32 { return makeSwap(d[0], d[1], d[4], *(u64*)((u8*)d + 48), o); });
  M(K_FAC, 15, [](u64, u64, u64 w, u32* d, u64, u64, u64* o) -> u32 { return makeSwap(d[0], d[1], d[2], w, o); });
  M(K_ADA, 7, [](u64, u32 i, u64* o) -> u32 { *o = i ? 0 : (u64)&g_out; return i ? 0x887A0002 : 0; });
  M(K_ADA, 8, [](u64, u8* d) -> u32 { adapterDesc(d, false); return 0; }); M(K_ADA, 10, [](u64, u8* d) -> u32 { adapterDesc(d, true); return 0; });
  M(K_ADA, 9, [](u64, void*, u64* v) -> u32 { if (v) *v = 1ull << 48; return 0; });
  M(K_OUT, 7, [](u64, u8* d) -> u32 { memset(d, 0, 96); const char* n = "\\\\.\\DISPLAY1"; for (int i = 0; n[i]; i++) ((u16*)d)[i] = n[i]; int* r = (int*)(d + 64); r[2] = 1920; r[3] = 1080; r[4] = 1; r[5] = 1; return 0; });
  M(K_OUT, 8, [](u64, u32 f, u32, u32* n, u32* d) -> u32 { static const u32 S[3][2] = {{1280, 720}, {1600, 900}, {1920, 1080}}; if (d) for (u32 i = 0; i < *n && i < 3; i++) { u32 v[7] = {S[i][0], S[i][1], 60, 1, f, 1, 0}; memcpy(d + i * 7, v, 28); } *n = 3; return 0; });
  M(K_OUT, 9, [](u64, u32* a, u32* b, u64) -> u32 { memcpy(b, a, 28); if (!b[2]) { b[2] = 60; b[3] = 1; } return 0; });
  M(K_OUT, 10, [](u64) -> u32 { std::this_thread::sleep_for(std::chrono::milliseconds(8)); return 0; });
  M(K_DXDEV, 7, [](u64, u64* o) -> u32 { *o = (u64)&g_ada; return 0; }); M(K_DXDEV, 10, [](u64) -> u32 { return 0; }); M(K_DXDEV, 12, [](u64) -> u32 { return 0; });
  M(K_DXDEV, 13, [](u64, u32* n) -> u32 { *n = 2; return 0; });
  M(K_SWAP, 7, [](u64, void*, u64* o) -> u32 { vc(g_dev, 1); *o = g_devW; return 0; }); M(K_SWAP, 8, present);
  M(K_SWAP, 9, [](u64, u32, void*, u64* o) -> u32 { if (!g_back) return 0x80004005; vc(g_back, 1); *o = wrap(g_back, K_TEX); return 0; });
  M(K_SWAP, 10, [](u64) -> u32 { return 0; }); M(K_SWAP, 11, [](u64, u32* f, u64* o) -> u32 { if (f) *f = 0; if (o) *o = 0; return 0; });
  M(K_SWAP, 12, [](u64, u32* d) -> u32 { memset(d, 0, 72); d[0] = g_bw; d[1] = g_bh; d[2] = 60; d[3] = 1; d[4] = g_fmt; d[7] = 1; d[9] = 0x20; d[10] = 2; *(u64*)((u8*)d + 48) = g_wnd; d[14] = 1; return 0; });
  M(K_SWAP, 13, [](u64, u32, u32 w, u32 h, u32 f) -> u32 { backBuffer(w, h, f); return 0; }); M(K_SWAP, 14, [](u64) -> u32 { return 0; });
  M(K_SWAP, 15, [](u64, u64* o) -> u32 { *o = (u64)&g_out; return 0; }); M(K_SWAP, 16, [](u64) -> u32 { return 0x887A000B; });
  M(K_SWAP, 17, [](u64, u32* n) -> u32 { *n = (u32)g_frames; return 0; });
}

static void start() {
  static std::once_flag once; std::call_once(once, [] {
    setenv("DXVK_WSI_DRIVER", "Android", 1); setenv("DXVK_LOG_PATH", cfg.saveDir.c_str(), 0);
    if (!g_cacheDir.empty()) { setenv("DXVK_STATE_CACHE_PATH", g_cacheDir.c_str(), 0); setenv("MESA_SHADER_CACHE_DIR", g_cacheDir.c_str(), 0); }  // keep compiled shaders between launches
    // Experiment: the translated game writes mapped buffers with ordered stores, which may be slow on uncached memory
    setenv("DXVK_CONFIG", "d3d11.cachedDynamicResources = a", 0);
    registerHost();
    u32 want = 0xb000, got = 0, r = D3D11CreateDevice(nullptr, 1, nullptr, 0, &want, 1, 7, &g_dev, &got, &g_ctx);
    if (r || !g_dev || !g_ctx) fatal("DXVK gave no Direct3D 11 device: %08x", r);
    for (int k = 0; k < K_N; k++) {
      int n = k == K_CTX ? 116 : k == K_DEV ? 44 : 24; g_vt[k] = new u64[n];
      for (int i = 0; i < n; i++) slot(k, i, [k, i](Ctx* c) { fatal("d3d object kind %d has no function %d (%llx, %llx, %llx)", k, i, c->gpr[2], c->gpr[8], c->gpr[9]); });
      M(k, 0, query); M(k, 1, addRef); M(k, 2, release);
    }
    buildDevice(); buildObjects(); buildContext(); buildDxgi();
    g_devW = wrap(g_dev, K_DEV); g_ctxW = wrap(g_ctx, K_CTX);
    g_fac = {g_vt[K_FAC], nullptr, K_FAC}; g_ada = {g_vt[K_ADA], nullptr, K_ADA}; g_out = {g_vt[K_OUT], nullptr, K_OUT};
    g_dxdev = {g_vt[K_DXDEV], nullptr, K_DXDEV}; g_swap = {g_vt[K_SWAP], nullptr, K_SWAP};
    rlog("renderer: DXVK, feature level %x", got);
  });
}
void reg_d3d() {
  DEF("D3D11CreateDevice", [](u64, u32, u64, u32, u32*, u32, u32, u64* dev, u32* got, u64* ctx) -> u32 {
    start(); if (dev) { vc(g_dev, 1); *dev = g_devW; } if (got) *got = 0xb000; if (ctx) { vc(g_ctx, 1); *ctx = g_ctxW; } return 0; });
  for (const char* n : {"CreateDXGIFactory", "CreateDXGIFactory1"}) DEF(n, [](void*, u64* o) -> u32 { start(); *o = (u64)&g_fac; return 0; });
  DEF("CreateDXGIFactory2", [](u32, void*, u64* o) -> u32 { start(); *o = (u64)&g_fac; return 0; });
}
