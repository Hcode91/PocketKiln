// PocketKiln - 64-bit iPhone games: the Objective-C runtime (Apple's modern ABI).
// Classes keep Apple's object layout ({ isa, superclass, cache, bits } and class_ro_t), so the game's own classes
// are used where they are in its image; the runtime keeps its method tables beside them. PocketKiln's own classes
// (Foundation, UIKit, Metal...) are made with the same layout by def_class.
// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace ios64 {

struct objc_object;
struct objc_class;
using id = objc_object*;
using Class = objc_class*;
using SEL = const char*;
using IMP = void*;

struct objc_object { Class isa; };
// Apple's objc_class: isa, superclass, cache (buckets, mask/flags), bits (class_ro_t* and flags)
struct objc_class : objc_object { Class superclass; void* cache_buckets; uint64_t cache_mask; uint64_t bits; };

class Image;

// selectors: one pointer per name
SEL sel(const char* name);
// classes
Class class_named(const char* name);   // nullptr if none
Class def_class(const char* name, Class super, size_t ivar_bytes);   // or the existing one of that name
void def_method(Class c, const char* sel, IMP imp, const char* types = "v@:");
void def_cmethod(Class c, const char* sel, IMP imp, const char* types = "v@:");
size_t instance_size(Class c);
const char* class_name(Class c);
Class class_of(id o);
bool is_kind(id o, Class c);
IMP lookup(Class c, SEL s);   // nullptr if none
// the Objective-C classes, selectors and categories of a loaded image (after its binds, before its initialisers)
void objc_load_image(Image& img);
// then its +load methods (after its initialisers)
void objc_call_loads(Image& img);
// an imported class symbol ("_OBJC_CLASS_$_UIView", "_OBJC_METACLASS_$_UIView"): the class, made empty if
// PocketKiln has none yet (so the game's subclasses still have a superclass)
uint64_t objc_class_symbol(const std::string& name);
uint64_t objc_lookup(const std::string& name);   // libobjc's functions

// objects
id alloc(Class c, size_t extra = 0);
id retain(id o);
void release(id o);
id autorelease(id o);
void* pool_push();
void pool_pop(void* p);

} // namespace ios64

// messaging from C++: msg<R>(obj, "sel:", args...)
extern "C" void ios64_objc_msgSend();
namespace ios64 {
template <class R = id, class... A> R msg(const void* o, const char* s, A... a) {
    using F = R (*)(const void*, SEL, A...);
    return ((F)(void*)&ios64_objc_msgSend)(o, sel(s), a...);
}
}
