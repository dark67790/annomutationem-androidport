// Vulkan renderer only (libmain_vk.so): the game's OpenGL ES drawing runs on ANGLE, which runs on Vulkan.
// With a custom driver (a zip the player imported, such as Turnip), libadrenotools opens that driver in place of the system one,
// and ANGLE is told its vkGetInstanceProcAddr through ANGLE_VK_GIPA (see tools/angle_patch.py). This runs when the library loads,
// before anything touches EGL. The Java side sets ANNO_DRIVER_DIR (ends in /), ANNO_DRIVER_LIB and ANNO_NATIVE_DIR.
#include <adrenotools/driver.h>
#include <android/log.h>
#include <dlfcn.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

std::string g_driverNote = "Vulkan (system driver)";
#ifndef ANNO_DXVK
__attribute__((constructor))  // the DXVK build calls it later, from the hook below
#endif
static void pickDriver() {
  const char* dir = getenv("ANNO_DRIVER_DIR"); const char* lib = getenv("ANNO_DRIVER_LIB"); const char* hooks = getenv("ANNO_NATIVE_DIR");
  if (!dir || !*dir || !lib || !*lib || !hooks) return;
  void* h = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, nullptr, (std::string(hooks) + "/").c_str(), dir, lib, nullptr, nullptr);
  void* gipa = h ? dlsym(h, "vkGetInstanceProcAddr") : nullptr;
  if (!gipa) { g_driverNote = std::string("Vulkan: the custom driver ") + lib + " did not load (" + (h ? "no vkGetInstanceProcAddr" : dlerror() ? dlerror() : "adrenotools failed") + "), using the system driver"; __android_log_print(ANDROID_LOG_WARN, "anno", "%s", g_driverNote.c_str()); return; }
  char v[32]; snprintf(v, sizeof v, "%llx", (unsigned long long)(uintptr_t)gipa); setenv("ANGLE_VK_GIPA", v, 1);
  g_driverNote = std::string("Vulkan with the custom driver ") + lib;
  __android_log_print(ANDROID_LOG_INFO, "anno", "%s", g_driverNote.c_str());
}
#ifdef ANNO_DXVK
#include <unistd.h>
void rlog(const char* fmt, ...);
// Vulkan's entry point for DXVK, from the chosen custom driver or else the system's.
// The driver is picked here and not at load time, when adrenotools may not have set itself up yet.
static void* driverEntry() {
  static void* f = [] {
    pickDriver();
    const char* dir = getenv("ANNO_DRIVER_DIR"); const char* lib = getenv("ANNO_DRIVER_LIB");
    if (dir && lib && *lib) rlog("driver file %s%s: %s", dir, lib, access((std::string(dir) + lib).c_str(), R_OK) ? "MISSING" : "found");
    rlog("driver: %s", g_driverNote.c_str());
    if (const char* v = getenv("ANGLE_VK_GIPA")) return (void*)(uintptr_t)strtoull(v, nullptr, 16);  // set by pickDriver for a custom driver
    void* h = dlopen("libvulkan.so", RTLD_NOW); return h ? dlsym(h, "vkGetInstanceProcAddr") : nullptr;
  }();
  return f;
}
// DXVK 1.9.2 (libhp_dxvk_192) imports this one Vulkan function; ours comes first when the libraries are linked, so it lands here
extern "C" __attribute__((visibility("default"))) void* vkGetInstanceProcAddr(void* instance, const char* name) {
  auto f = (void* (*)(void*, const char*))driverEntry();
  return f ? f(instance, name) : nullptr;
}
// The 2.4.1 build from the Frostpunk port asks for the entry point by this name instead
extern "C" __attribute__((visibility("default"))) void* frostpunk_dxvk_get_instance_proc_addr() { return driverEntry(); }
#endif
