// Part of runtime.cpp: asks a game made with Unity (il2cpp) where the thing is that its hands are for, through the
// functions il2cpp offers to any plugin, so that a finger on the picture lands on it in depth too. Only looks; changes nothing.

struct Il2cpp {
    void *(*domain_get)(); const void **(*domain_get_assemblies)(const void *, size_t *); const void *(*assembly_get_image)(const void *);
    void *(*class_from_name)(const void *, const char *, const char *); const void *(*class_get_method_from_name)(void *, const char *, int);
    void *(*runtime_invoke)(const void *, void *, void **, void **); const void *(*class_get_type)(void *); void *(*type_get_object)(const void *);
    void *(*object_unbox)(void *); void *(*thread_current)(); uint32_t (*array_length)(void *); void *(*object_get_class)(void *);
    uintptr_t (*gchandle_new_weakref)(void *, bool); void *(*gchandle_get_target)(uintptr_t); void (*gchandle_free)(uintptr_t);   // 32 bits in older Unitys, a pointer in newer ones: this fits both
    bool ok = false;
};
/** A game for bare hands that is known here: the class of the thing (a box as big as its scale), and the class that knows the middle of its world. */
struct Known { const char *space, *thing, *originSpace, *origin, *middle, *camera; };
const Known KNOWN[] = {
    {"DigitalLove.Game.SpaceShaping.Cube", "CubeView", "DigitalLove.XR", "OVROriginBehaviour", "get_CurrentPosition", "get_Cam"},   // Our Space
};

class Asker {
public:
    /** From the game's own main thread, once a frame. */
    void ask(const Pose &room, const Pose &head) {
        if (given) return;
        if (!api.ok && !open()) return;
        if (!api.thread_current()) return;
        if (!known && !find()) { if (++tries > 600) given = true; return; }
        if (--wait <= 0) { keep(0, living(thingClass)); keep(1, living(originClass)); wait = kept[0] && kept[1] ? 90 : 8; }
        void *thing = kept[0] ? api.gchandle_get_target(kept[0]) : nullptr, *origin = kept[1] ? api.gchandle_get_target(kept[1]) : nullptr;
        if (thing && !on(thing)) thing = nullptr;          // switched off: another one takes its place
        V3 c, s, o; void *cam = origin ? call(origin, known->camera) : nullptr, *eyes = cam ? call(cam, "get_transform") : nullptr, *rig = eyes ? call(eyes, "get_parent") : nullptr;
        if (!rig) { controls.target(false, {}, {}); return; }
        if (vector(origin, known->middle, o) && inside(rig, o)) { V3 p = (room * Pose{{}, o}).p; if (len(p - head.p) < 1.2f) controls.middle(p); }   // until the game has put it in front of the player it's anywhere
        void *box = thing ? call(thing, "get_transform") : nullptr;
        bool seen = box && vector(box, "get_position", c) && vector(box, "get_lossyScale", s) && inside(rig, c);
        if (!seen) wait = std::min(wait, 8);
        controls.target(seen, (room * Pose{{}, c}).p, s * .5f);
        if (seen && !told) { told = true; LOG("the thing to hold is %.2f wide, %.2f %.2f %.2f from the floor's middle", s.x, c.x, c.y, c.z); }
    }
private:
    Il2cpp api; const Known *known = nullptr; void *thingClass = nullptr, *originClass = nullptr, *resources = nullptr;
    uintptr_t kept[2] = {};                               // weakly: the game may throw them away
    int tries = 0, wait = 0; bool given = false, told = false;

    bool open() {
        void *lib = dlopen("libil2cpp.so", RTLD_NOW | RTLD_NOLOAD);
        if (!lib) { if (++tries > 2000) given = true; return false; }
        bool all = true;
#define GET(n) all &= (api.n = (decltype(api.n))dlsym(lib, "il2cpp_" #n)) != nullptr;
        GET(domain_get) GET(domain_get_assemblies) GET(assembly_get_image) GET(class_from_name) GET(class_get_method_from_name) GET(runtime_invoke) GET(class_get_type) GET(type_get_object)
        GET(object_unbox) GET(thread_current) GET(array_length) GET(object_get_class) GET(gchandle_new_weakref) GET(gchandle_get_target) GET(gchandle_free)
#undef GET
        tries = 0; api.ok = all; given = !all;
        if (!all) LOG("this game can't be asked where things are");
        return all;
    }
    void keep(int i, void *o) { if (kept[i]) api.gchandle_free(kept[i]); kept[i] = o ? api.gchandle_new_weakref(o, false) : 0; }
    void *classOf(const char *space, const char *name) {
        size_t n = 0; const void **all = api.domain_get_assemblies(api.domain_get(), &n);
        for (size_t i = 0; i < n; ++i) if (void *k = api.class_from_name(api.assembly_get_image(all[i]), space, name)) return k;
        return nullptr;
    }
    bool find() {
        if (tries % 60) return false;
        for (const Known &k : KNOWN) if ((thingClass = classOf(k.space, k.thing)) && (originClass = classOf(k.originSpace, k.origin)) && (resources = classOf("UnityEngine", "Resources"))) { known = &k; LOG("a game that is known here: %s", k.thing); return true; }
        return false;
    }
    void *call(void *o, const char *name, void **args = nullptr, int n = 0, void *k = nullptr) {
        const void *m = api.class_get_method_from_name(k ? k : api.object_get_class(o), name, n);
        void *thrown = nullptr, *r = m ? api.runtime_invoke(m, o, args, &thrown) : nullptr;
        return thrown ? nullptr : r;
    }
    bool vector(void *o, const char *name, V3 &v) { void *r = o ? call(o, name) : nullptr; if (!r) return false; memcpy(&v, api.object_unbox(r), 12); return true; }
    bool on(void *o) { void *r = call(o, "get_isActiveAndEnabled"); return r && *(bool *)api.object_unbox(r); }
    /** The one in the scene that is switched on. */
    void *living(void *k) {
        void *type = api.type_get_object(api.class_get_type(k)), *args[]{type}, *all = call(nullptr, "FindObjectsOfTypeAll", args, 1, resources);
        uint32_t n = all ? api.array_length(all) : 0;
        for (uint32_t i = 0; i < n; ++i) { void *o = ((void **)((char *)all + 32))[i]; if (o && on(o)) return o; }
        return nullptr;
    }
    bool inside(void *rig, V3 &p) { V3 w = p; void *args[]{&w}, *r = call(rig, "InverseTransformPoint", args, 1); if (!r) return false; memcpy(&p, api.object_unbox(r), 12); p.z = -p.z; return true; }   // Unity's z goes the other way
};
Asker asker;
