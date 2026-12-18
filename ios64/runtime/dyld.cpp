// PocketKiln - 64-bit iPhone games: dyld's calls (the loaded images, dlopen / dlsym) and getsectiondata.
// SPDX-License-Identifier: MIT
#include "ios64_rt.h"
#include "../loader/macho.h"

#include <cstring>
#include <mutex>
#include <string>
#include <vector>

extern "C" void ios64_tlv_get_addr();   // loader/macho.cpp

namespace ios64 {

struct Loaded { Image* img; std::string path; };
static std::mutex g_mu;
static std::vector<Loaded> g_images;
static std::vector<void (*)(const void*, intptr_t)> g_add_cbs;

void add_image(Image* img, const std::string& path) {
    std::vector<void (*)(const void*, intptr_t)> cbs;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_images.push_back({img, path});
        cbs = g_add_cbs;
    }
    for (auto cb : cbs) cb((const void*)(uintptr_t)img->base(), (intptr_t)img->slide());
}

extern "C" uint32_t ios64_dyld_image_count() { std::lock_guard<std::mutex> lk(g_mu); return (uint32_t)g_images.size(); }
extern "C" const void* ios64_dyld_get_image_header(uint32_t i) {
    std::lock_guard<std::mutex> lk(g_mu);
    return i < g_images.size() ? (const void*)(uintptr_t)g_images[i].img->base() : nullptr;
}
extern "C" const char* ios64_dyld_get_image_name(uint32_t i) {
    std::lock_guard<std::mutex> lk(g_mu);
    return i < g_images.size() ? g_images[i].path.c_str() : nullptr;
}
extern "C" intptr_t ios64_dyld_get_image_vmaddr_slide(uint32_t i) {
    std::lock_guard<std::mutex> lk(g_mu);
    return i < g_images.size() ? (intptr_t)g_images[i].img->slide() : 0;
}
extern "C" void ios64_dyld_register_func_for_add_image(void (*cb)(const void*, intptr_t)) {
    std::vector<Loaded> now;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_add_cbs.push_back(cb);
        now = g_images;
    }
    for (auto& l : now) cb((const void*)(uintptr_t)l.img->base(), (intptr_t)l.img->slide());
}
extern "C" void ios64_dyld_register_func_for_remove_image(void*) {}

extern "C" uint8_t* ios64_getsectiondata(const void* mh, const char* seg, const char* sect, unsigned long* size) {
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& l : g_images)
        if ((const void*)(uintptr_t)l.img->base() == mh)
            if (const Section* s = l.img->section(seg, sect)) { if (size) *size = s->size; return (uint8_t*)(uintptr_t)s->addr; }
    if (size) *size = 0;
    return nullptr;
}

// dlopen: the game's own frameworks and Apple's are already "loaded": a handle that dlsym looks everything up in
static char g_dl_handle;
static thread_local const char* t_dlerr = nullptr;
extern "C" void* ios64_dlopen(const char* path, int) { (void)path; return &g_dl_handle; }
extern "C" int ios64_dlclose(void*) { return 0; }
extern "C" const char* ios64_dlerror() { const char* e = t_dlerr; t_dlerr = nullptr; return e; }
extern "C" void* ios64_dlsym(void*, const char* name) {
    std::string n = std::string("_") + (name ? name : "");
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto& l : g_images) if (uint64_t a = l.img->exported(n)) return (void*)(uintptr_t)a;
    }
    if (uint64_t a = resolve_system(n)) return (void*)(uintptr_t)a;
    t_dlerr = "symbol not found";
    return nullptr;
}

struct Sym { const char* name; const void* addr; };
#define W(n, f) {n, (const void*)&f}
static const Sym k_dyld[] = {
    W("__dyld_image_count", ios64_dyld_image_count), W("__dyld_get_image_header", ios64_dyld_get_image_header),
    W("__dyld_get_image_name", ios64_dyld_get_image_name), W("__dyld_get_image_vmaddr_slide", ios64_dyld_get_image_vmaddr_slide),
    W("__dyld_register_func_for_add_image", ios64_dyld_register_func_for_add_image),
    W("__dyld_register_func_for_remove_image", ios64_dyld_register_func_for_remove_image),
    W("_getsectiondata", ios64_getsectiondata), W("_dlopen", ios64_dlopen), W("_dlclose", ios64_dlclose),
    W("_dlerror", ios64_dlerror), W("_dlsym", ios64_dlsym), W("__tlv_bootstrap", ios64_tlv_get_addr),
};
#undef W
uint64_t dyld_lookup(const std::string& name) {
    for (auto& s : k_dyld) if (name == s.name) return (uint64_t)(uintptr_t)s.addr;
    return 0;
}

} // namespace ios64
