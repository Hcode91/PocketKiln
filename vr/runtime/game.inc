// Part of runtime.cpp: asks a game made with Unity (il2cpp) where the thing is that its hands are for, through the
// functions il2cpp offers to any plugin, so that a finger on the picture lands on it in depth too. Only looks; changes nothing.

struct Il2cpp {
    void *(*domain_get)(); const void **(*domain_get_assemblies)(const void *, size_t *); const void *(*assembly_get_image)(const void *);
    void *(*class_from_name)(const void *, const char *, const char *); const void *(*class_get_method_from_name)(void *, const char *, int);
    void *(*runtime_invoke)(const void *, void *, void **, void **); const void *(*class_get_type)(void *); void *(*type_get_object)(const void *);
    void *(*object_unbox)(void *); void *(*thread_current)(); uint32_t (*array_length)(void *); void *(*object_get_class)(void *); const uint16_t *(*string_chars)(void *);
    uintptr_t (*gchandle_new_weakref)(void *, bool); void *(*gchandle_get_target)(uintptr_t); void (*gchandle_free)(uintptr_t);   // 32 bits in older Unitys, a pointer in newer ones: this fits both
    bool ok = false;
};
/** A game for bare hands that is known here: the class of the thing (a box as big as its scale), and the class that knows the middle of its world. */
struct Known { const char *space, *thing, *originSpace, *origin, *middle, *camera, *spotSpace, *spot, *spotName; };
const Known KNOWN[] = {
    {"DigitalLove.Game.SpaceShaping.Cube", "CubeView", "DigitalLove.XR", "OVROriginBehaviour", "get_CurrentPosition", "get_Cam", "DigitalLove.Game.SpaceShaping", "FieldPlanetBehaviour", "Planet"},   // Our Space
};

class Asker {
public:
    /** From the game's own main thread, once a frame. */
    void ask(const Pose &room, const Pose &head) {
        if (given) return;
        if (!api.ok && !open()) return;
        if (!api.thread_current()) return;
        if (!known && !find()) { if (++tries > 600) given = true; return; }
        if (--wait <= 0) { bool there = living(thingClass, kept, Controls::MOST) > 0; there &= living(originClass, keptOrigin, 1) > 0; wait = there ? 45 : 8; }
        void *origin = keptOrigin[0] ? api.gchandle_get_target(keptOrigin[0]) : nullptr;
        V3 c, s, o; void *cam = origin ? call(origin, known->camera) : nullptr, *eyes = cam ? call(cam, "get_transform") : nullptr, *rig = eyes ? call(eyes, "get_parent") : nullptr;
        if (!rig) { controls.targets(nullptr, 0); return; }
        if (vector(origin, known->middle, o) && inside(rig, o)) { V3 p = (room * Pose{{}, o}).p; if (len(p - head.p) < 1.2f) controls.middle(p); }   // until the game has put it in front of the player it's anywhere
        Controls::Thing all[Controls::MOST]; int n = 0;
        for (uintptr_t k : kept) {
            void *thing = k ? api.gchandle_get_target(k) : nullptr, *box = thing && on(thing) ? call(thing, "get_transform") : nullptr;
            if (box && vector(box, "get_position", c) && vector(box, "get_lossyScale", s) && inside(rig, c)) all[n++] = {(room * Pose{{}, c}).p, s * .5f};
        }
        if (!n || n != told) wait = std::min(wait, 8);     // one went or came: look again soon
        controls.targets(all, n);
        if (--spotWait <= 0) {                             // what things are carried to; the ends of the journey (Origin, Destination) aren't
            spotWait = 30; int found = spotClass ? living(spotClass, keptSpots, Controls::SPOTS) : 0, good = 0; V3 p[Controls::SPOTS];
            for (int i = 0; i < found; ++i) {
                void *o = api.gchandle_get_target(keptSpots[i]), *at = o ? call(o, "get_transform") : nullptr, *name = o ? call(o, "get_name") : nullptr; V3 q;
                bool planet = name != nullptr; for (int c = 0; planet && known->spotName[c]; ++c) planet = api.string_chars(name)[c] == known->spotName[c];
                if (planet && at && vector(at, "get_position", q) && inside(rig, q)) p[good++] = (room * Pose{{}, q}).p;
            }
            controls.spots(p, good);
        }
        if (n != told) { told = n; LOG("things to hold: %d", n); }
    }
private:
    Il2cpp api; const Known *known = nullptr; void *thingClass = nullptr, *originClass = nullptr, *spotClass = nullptr, *resources = nullptr;
    uintptr_t kept[Controls::MOST] = {}, keptOrigin[1] = {}, keptSpots[Controls::SPOTS] = {};
    int spotWait = 0;                              // weakly: the game may throw them away
    int tries = 0, wait = 0; bool given = false; int told = 0;

    bool open() {
        void *lib = dlopen("libil2cpp.so", RTLD_NOW | RTLD_NOLOAD);
        if (!lib) { if (++tries > 2000) given = true; return false; }
        bool all = true;
#define GET(n) all &= (api.n = (decltype(api.n))dlsym(lib, "il2cpp_" #n)) != nullptr;
        GET(domain_get) GET(domain_get_assemblies) GET(assembly_get_image) GET(class_from_name) GET(class_get_method_from_name) GET(runtime_invoke) GET(class_get_type) GET(type_get_object)
        GET(object_unbox) GET(thread_current) GET(array_length) GET(object_get_class) GET(string_chars) GET(gchandle_new_weakref) GET(gchandle_get_target) GET(gchandle_free)
#undef GET
        tries = 0; api.ok = all; given = !all;
        if (!all) LOG("this game can't be asked where things are");
        return all;
    }
    void *classOf(const char *space, const char *name) {
        size_t n = 0; const void **all = api.domain_get_assemblies(api.domain_get(), &n);
        for (size_t i = 0; i < n; ++i) if (void *k = api.class_from_name(api.assembly_get_image(all[i]), space, name)) return k;
        return nullptr;
    }
    bool find() {
        if (tries % 60) return false;
        for (const Known &k : KNOWN) if ((thingClass = classOf(k.space, k.thing)) && (originClass = classOf(k.originSpace, k.origin)) && (resources = classOf("UnityEngine", "Resources"))) { known = &k; spotClass = classOf(k.spotSpace, k.spot); LOG("a game that is known here: %s", k.thing); return true; }
        return false;
    }
    void *call(void *o, const char *name, void **args = nullptr, int n = 0, void *k = nullptr) {
        const void *m = api.class_get_method_from_name(k ? k : api.object_get_class(o), name, n);
        void *thrown = nullptr, *r = m ? api.runtime_invoke(m, o, args, &thrown) : nullptr;
        return thrown ? nullptr : r;
    }
    bool vector(void *o, const char *name, V3 &v) { void *r = o ? call(o, name) : nullptr; if (!r) return false; memcpy(&v, api.object_unbox(r), 12); return true; }
    bool on(void *o) { void *r = call(o, "get_isActiveAndEnabled"); return r && *(bool *)api.object_unbox(r); }
    /** Those in the scene that are switched on, into these handles; how many. */
    int living(void *k, uintptr_t *into, int room) {
        void *type = api.type_get_object(api.class_get_type(k)), *args[]{type}, *all = call(nullptr, "FindObjectsOfTypeAll", args, 1, resources);
        uint32_t n = all ? api.array_length(all) : 0; int found = 0;
        for (int i = 0; i < room; ++i) if (into[i]) { api.gchandle_free(into[i]); into[i] = 0; }
        for (uint32_t i = 0; i < n && found < room; ++i) { void *o = ((void **)((char *)all + 32))[i]; if (o && on(o)) into[found++] = api.gchandle_new_weakref(o, false); }
        return found;
    }
    bool inside(void *rig, V3 &p) { V3 w = p; void *args[]{&w}, *r = call(rig, "InverseTransformPoint", args, 1); if (!r) return false; memcpy(&p, api.object_unbox(r), 12); p.z = -p.z; return true; }   // Unity's z goes the other way
};
Asker asker;
