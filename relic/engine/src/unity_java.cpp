// PocketKiln - the Java side of Android for 32-bit games (see unity_java.h): object references, and the JNIEnv and
// JavaVM function tables in the game's memory.
#include "unity_java.h"

#include <cstring>

namespace po {

namespace {
const char *kTypes[] = {"Object", "Boolean", "Byte", "Char", "Short", "Int", "Long", "Float", "Double", "Void"};
const char *kPrims[] = {"Boolean", "Byte", "Char", "Short", "Int", "Long", "Float", "Double"};
const uint32_t kPrimSize[] = {1, 1, 2, 2, 4, 8, 4, 8};
const char kPrimSig[] = "ZBCSIJFD";
constexpr uint32_t kRefBase = 0x00100000;     // references: low, unmapped addresses, so using one as a pointer faults
constexpr uint32_t kMemberBase = 0x00800000;

struct ThreadJava {
    std::vector<std::vector<uint32_t>> frames;
    JRef pending;
};
thread_local ThreadJava t_java;

std::vector<std::string> jni_names() {
    std::vector<std::string> n = {"reserved0", "reserved1", "reserved2", "reserved3", "GetVersion", "DefineClass",
        "FindClass", "FromReflectedMethod", "FromReflectedField", "ToReflectedMethod", "GetSuperclass",
        "IsAssignableFrom", "ToReflectedField", "Throw", "ThrowNew", "ExceptionOccurred", "ExceptionDescribe",
        "ExceptionClear", "FatalError", "PushLocalFrame", "PopLocalFrame", "NewGlobalRef", "DeleteGlobalRef",
        "DeleteLocalRef", "IsSameObject", "NewLocalRef", "EnsureLocalCapacity", "AllocObject", "NewObject",
        "NewObjectV", "NewObjectA", "GetObjectClass", "IsInstanceOf", "GetMethodID"};
    for (const char *t : kTypes) for (const char *v : {"", "V", "A"}) n.push_back(std::string("Call") + t + "Method" + v);
    for (const char *t : kTypes) for (const char *v : {"", "V", "A"}) n.push_back(std::string("CallNonvirtual") + t + "Method" + v);
    n.push_back("GetFieldID");
    for (int i = 0; i < 9; i++) n.push_back(std::string("Get") + kTypes[i] + "Field");
    for (int i = 0; i < 9; i++) n.push_back(std::string("Set") + kTypes[i] + "Field");
    n.push_back("GetStaticMethodID");
    for (const char *t : kTypes) for (const char *v : {"", "V", "A"}) n.push_back(std::string("CallStatic") + t + "Method" + v);
    n.push_back("GetStaticFieldID");
    for (int i = 0; i < 9; i++) n.push_back(std::string("GetStatic") + kTypes[i] + "Field");
    for (int i = 0; i < 9; i++) n.push_back(std::string("SetStatic") + kTypes[i] + "Field");
    for (const char *s : {"NewString", "GetStringLength", "GetStringChars", "ReleaseStringChars", "NewStringUTF",
                          "GetStringUTFLength", "GetStringUTFChars", "ReleaseStringUTFChars", "GetArrayLength",
                          "NewObjectArray", "GetObjectArrayElement", "SetObjectArrayElement"})
        n.push_back(s);
    for (const char *p : kPrims) n.push_back(std::string("New") + p + "Array");
    for (const char *p : kPrims) n.push_back(std::string("Get") + p + "ArrayElements");
    for (const char *p : kPrims) n.push_back(std::string("Release") + p + "ArrayElements");
    for (const char *p : kPrims) n.push_back(std::string("Get") + p + "ArrayRegion");
    for (const char *p : kPrims) n.push_back(std::string("Set") + p + "ArrayRegion");
    for (const char *s : {"RegisterNatives", "UnregisterNatives", "MonitorEnter", "MonitorExit", "GetJavaVM",
                          "GetStringRegion", "GetStringUTFRegion", "GetPrimitiveArrayCritical",
                          "ReleasePrimitiveArrayCritical", "GetStringCritical", "ReleaseStringCritical",
                          "NewWeakGlobalRef", "DeleteWeakGlobalRef", "ExceptionCheck", "NewDirectByteBuffer",
                          "GetDirectBufferAddress", "GetDirectBufferCapacity", "GetObjectRefType"})
        n.push_back(s);
    return n;
}

std::vector<char> param_kinds(const std::string &sig) {
    std::vector<char> v;
    size_t i = sig.find('(');
    if (i == std::string::npos) return v;
    i++;
    while (i < sig.size() && sig[i] != ')') {
        bool arr = false;
        while (i < sig.size() && sig[i] == '[') { arr = true; i++; }
        char ch = i < sig.size() ? sig[i] : 0;
        if (ch == 'L') {
            i = sig.find(';', i);
            if (i == std::string::npos) return v;
        }
        i++;
        v.push_back(arr || ch == 'L' ? 'L' : ch);
    }
    return v;
}

std::string short_name(const std::string &cls) { return cls.substr(cls.find_last_of('/') + 1); }

std::u16string to16(const std::string &s) {
    std::u16string r;
    for (size_t i = 0; i < s.size();) {
        uint8_t c = static_cast<uint8_t>(s[i]);
        uint32_t cp;
        int n;
        if (c < 0x80) cp = c, n = 1;
        else if (c < 0xe0) cp = c & 0x1f, n = 2;
        else if (c < 0xf0) cp = c & 0x0f, n = 3;
        else cp = c & 7, n = 4;
        for (int k = 1; k < n; k++) cp = cp << 6 | (i + k < s.size() ? static_cast<uint8_t>(s[i + k]) & 0x3f : 0);
        i += n;
        if (cp >= 0x10000) { cp -= 0x10000; r += static_cast<char16_t>(0xd800 + (cp >> 10)); r += static_cast<char16_t>(0xdc00 + (cp & 0x3ff)); }
        else r += static_cast<char16_t>(cp);
    }
    return r;
}
std::string to8(const char16_t *p, size_t n) {
    std::string r;
    for (size_t i = 0; i < n; i++) {
        uint32_t cp = p[i];
        if (cp >= 0xd800 && cp < 0xdc00 && i + 1 < n) cp = 0x10000 + ((cp - 0xd800) << 10) + (p[++i] - 0xdc00);
        if (cp < 0x80) r += static_cast<char>(cp);
        else if (cp < 0x800) { r += static_cast<char>(0xc0 | cp >> 6); r += static_cast<char>(0x80 | (cp & 63)); }
        else if (cp < 0x10000) { r += static_cast<char>(0xe0 | cp >> 12); r += static_cast<char>(0x80 | (cp >> 6 & 63)); r += static_cast<char>(0x80 | (cp & 63)); }
        else { r += static_cast<char>(0xf0 | cp >> 18); r += static_cast<char>(0x80 | (cp >> 12 & 63)); r += static_cast<char>(0x80 | (cp >> 6 & 63)); r += static_cast<char>(0x80 | (cp & 63)); }
    }
    return r;
}
}  // namespace

JObject::~JObject() { if (own_data && data && rt) rt->free(data); }
float JCall::f(size_t k) const { uint32_t u = k < n.size() ? static_cast<uint32_t>(n[k]) : 0; float v; std::memcpy(&v, &u, 4); return v; }
uint64_t JCall::string(const std::string &s) { ret = java.string(s); return 0; }

// ---- objects and references

JRef JavaWorld::string(const std::string &s) {
    auto o = std::make_shared<JObject>();
    o->kind = JObject::String;
    o->cls = "java/lang/String";
    o->text = s;
    return o;
}
JRef JavaWorld::instance(const std::string &cls) {
    auto o = std::make_shared<JObject>();
    o->cls = cls;
    return o;
}
JRef JavaWorld::klass(const std::string &name) {
    std::lock_guard<std::mutex> lk(mx_);
    auto &c = classes_[name];
    if (!c) { c = std::make_shared<JObject>(); c->kind = JObject::Class; c->cls = name; }
    return c;
}
static JRef array(Runtime &rt, uint32_t n, uint32_t esz, const char *cls) {
    auto o = std::make_shared<JObject>();
    o->kind = JObject::Array;
    o->cls = cls;
    o->rt = &rt;
    o->length = n;
    o->elem = esz;
    o->data = rt.malloc(n * esz + 8);
    o->own_data = true;
    std::memset(rt.mem.host(o->data), 0, n * esz + 8);
    return o;
}
JRef JavaWorld::bytes(uint32_t n) { return array(rt_, n, 1, "[B"); }
JRef JavaWorld::ints(const std::vector<int32_t> &v) {
    JRef o = array(rt_, static_cast<uint32_t>(v.size()), 4, "[I");
    std::memcpy(rt_.mem.host(o->data), v.data(), v.size() * 4);
    return o;
}
JRef JavaWorld::buffer(uint32_t n) {
    JRef o = array(rt_, n, 1, "java/nio/ByteBuffer");
    o->kind = JObject::Buffer;
    return o;
}

uint32_t JavaWorld::add_ref(const JRef &o) {
    if (!o) return 0;
    std::lock_guard<std::mutex> lk(mx_);
    uint32_t i;
    if (free_refs_.empty()) { i = static_cast<uint32_t>(refs_.size()); refs_.push_back(o); }
    else { i = free_refs_.back(); free_refs_.pop_back(); refs_[i] = o; }
    return kRefBase + i * 4;
}
void JavaWorld::drop_ref(uint32_t r) {
    if (r < kRefBase) return;
    JRef gone;  // destroyed outside the lock
    std::lock_guard<std::mutex> lk(mx_);
    uint32_t i = (r - kRefBase) / 4;
    if (i >= refs_.size() || !refs_[i]) return;
    gone = std::move(refs_[i]);
    refs_[i] = nullptr;
    free_refs_.push_back(i);
}
uint32_t JavaWorld::global(const JRef &o) { return add_ref(o); }
uint32_t JavaWorld::local(const JRef &o) {
    uint32_t r = add_ref(o);
    if (r && !t_java.frames.empty()) t_java.frames.back().push_back(r);
    return r;
}
JRef JavaWorld::get(uint32_t r) {
    if (r < kRefBase) return nullptr;
    std::lock_guard<std::mutex> lk(mx_);
    uint32_t i = (r - kRefBase) / 4;
    return i < refs_.size() ? refs_[i] : nullptr;
}

void JavaWorld::warn_once(const std::string &what) {
    std::lock_guard<std::mutex> lk(mx_);
    if (warned_.insert(what).second) rt_.log("%s", what.c_str());
}
void JavaWorld::throw_new(const std::string &cls, const std::string &msg) {
    t_java.pending = instance(cls);
    t_java.pending->text = msg;
}

uint32_t JavaWorld::member(const std::string &cls, const std::string &name, const std::string &sig, bool st, bool field) {
    std::string key = (field ? "f" : st ? "s" : "m") + cls + "." + name + sig;
    std::lock_guard<std::mutex> lk(mx_);
    auto it = member_index_.find(key);
    if (it != member_index_.end()) return it->second;
    members_.push_back({cls, name, sig, st, field});
    return member_index_[key] = kMemberBase + 4 * static_cast<uint32_t>(members_.size() - 1);
}

bool JavaWorld::is_a(std::string cls, const std::string &want) {
    if (want == "java/lang/Object") return true;
    for (int i = 0; i < 16; i++) {
        if (cls == want) return true;
        auto it = supers_.find(cls);
        if (it == supers_.end()) return false;
        cls = it->second;
    }
    return false;
}

uint64_t JavaWorld::invoke(Cpu &c, uint32_t self, uint32_t mid, ArgSource *src, gaddr jv, bool want_object, bool ctor) {
    Member m;
    {
        std::lock_guard<std::mutex> lk(mx_);
        uint32_t i = (mid - kMemberBase) / 4;
        if (mid < kMemberBase || i >= members_.size()) {
            rt_.log("JNI: call with an unknown method id 0x%x", mid);
            return 0;
        }
        m = members_[i];
    }
    JCall call{*this, c, m.cls, m.name, m.sig, get(self), {}, {}, nullptr};
    std::vector<char> kinds = param_kinds(m.sig);
    for (size_t i = 0; i < kinds.size(); i++) {
        char k = kinds[i];
        uint64_t v;
        if (jv) {
            gaddr p = jv + 8 * static_cast<uint32_t>(i);
            v = rt_.mem.read32(p);
            if (k == 'J' || k == 'D') v |= static_cast<uint64_t>(rt_.mem.read32(p + 4)) << 32;
            if (k == 'Z' || k == 'B') v &= 0xff;
        } else if (k == 'J' || k == 'D') v = src->next64();
        else if (k == 'F') {
            float f = static_cast<float>(src->nextd());
            uint32_t u;
            std::memcpy(&u, &f, 4);
            v = u;
        } else v = src->next32();
        call.n.push_back(v);
        call.o.push_back(k == 'L' ? get(static_cast<uint32_t>(v)) : nullptr);
    }
    if (ctor) call.ret = call.self = instance(m.cls);
    // the object's own class first, then the class named in the call, then any class
    JFn *fn = nullptr;
    auto look = [&](const std::string &n) { if (!fn) { auto it = methods_.find(n); if (it != methods_.end()) fn = &it->second; } };
    std::string ccls = m.cls;
    if (call.self && call.self->kind != JObject::Class) look(short_name(call.self->cls) + "." + m.name);
    for (int i = 0; i < 16 && !fn; i++) {
        look(short_name(ccls) + "." + m.name);
        auto it = supers_.find(ccls);
        if (it == supers_.end()) break;
        ccls = it->second;
    }
    if (m.name != "<init>") look(m.name);
    if (rt_.trace_calls) rt_.log("java: %s.%s%s%s", m.cls.c_str(), m.name.c_str(), m.sig.c_str(), fn ? "" : "  (not provided)");
    uint64_t r = 0;
    if (fn) r = (*fn)(call);
    else if (!ctor) {
        warn_once("java: " + m.cls + "." + m.name + m.sig + " isn't provided; the game gets an empty answer");
        std::string rt = m.sig.substr(m.sig.find(')') + 1);
        if (rt == "Ljava/lang/String;") call.ret = string("");
        else if (m.is_static && rt == "Ljava/lang/Object;") call.ret = instance(m.cls);  // a plugin's getInstance()
        else if (rt.size() > 2 && rt[0] == 'L') call.ret = instance(rt.substr(1, rt.size() - 2));
    }
    if (want_object || ctor) return local(call.ret);
    return r;
}

bool JavaWorld::has_native(const std::string &cls, const std::string &name) {
    if (natives_.count(short_name(cls) + "." + name)) return true;
    std::string sym = "Java_";
    for (char ch : cls) { if (ch == '_') sym += "_1"; else sym += ch == '/' ? '_' : ch; }
    if (gaddr a = rt_.symbol(sym + "_" + name)) { natives_[short_name(cls) + "." + name] = a; return true; }
    return false;
}

std::string JavaWorld::native_sig(const std::string &cls, const std::string &name) {
    auto it = native_sigs_.find(short_name(cls) + "." + name);
    return it == native_sigs_.end() ? "" : it->second;
}

uint64_t JavaWorld::call_native(Cpu &c, const std::string &cls, const std::string &name, const JRef &self,
                                const std::vector<uint32_t> &args, JRef *object) {
    if (!has_native(cls, name)) { warn_once("java: the game has no native " + cls + "." + name); return 0; }
    t_java.frames.emplace_back();
    std::vector<uint32_t> a = {env_, local(self ? self : klass(cls))};
    a.insert(a.end(), args.begin(), args.end());
    uint64_t r = c.call(natives_[short_name(cls) + "." + name], a);
    if (object) *object = get(static_cast<uint32_t>(r));
    std::vector<uint32_t> gone = std::move(t_java.frames.back());
    t_java.frames.pop_back();
    for (uint32_t x : gone) drop_ref(x);
    if (t_java.pending) {
        rt_.log("java: %s left an exception: %s %s", name.c_str(), t_java.pending->cls.c_str(), t_java.pending->text.c_str());
        t_java.pending = nullptr;
    }
    return r;
}

void JavaWorld::run_proxy(Cpu &c, const JRef &proxy, const std::string &method, const std::vector<JRef> &args) {
    auto it = proxy->num.find("proxy");
    if (it == proxy->num.end()) return;
    auto a = std::make_shared<JObject>();
    a->kind = JObject::ObjectArray;
    a->cls = "[Ljava/lang/Object;";
    a->items = args;
    call_native(c, "com/unity3d/player/ReflectionHelper", "nativeProxyInvoke", nullptr, {static_cast<uint32_t>(it->second), local(string(method)), local(a)});
}

// ---- the function tables

JavaWorld::JavaWorld(Runtime &rt) : rt_(rt) { install_table(); }

void JavaWorld::install_table() {
    std::vector<std::string> names = jni_names();
    env_ = rt_.malloc(4 + 4 * static_cast<uint32_t>(names.size()));
    gaddr table = env_ + 4;
    rt_.mem.write32(env_, table);
    Runtime &rt = rt_;
    std::map<std::string, HostFn> f;

    f["GetVersion"] = [](Cpu &c) { c.ret(0x00010006); };
    f["FindClass"] = [this, &rt](Cpu &c) {
        std::string n = rt.read_string(c.arg(1));
        for (char &ch : n) if (ch == '.') ch = '/';
        if (!known_classes.count(n) && n[0] != '[') {
            if (rt.trace_calls) rt.log("java: class %s doesn't exist", n.c_str());
            throw_new("java/lang/ClassNotFoundException", n);
            c.ret(0);
            return;
        }
        c.ret(local(klass(n)));
    };
    auto from_reflected = [this](Cpu &c) { JRef o = get(c.arg(1)); c.ret(o ? o->member : 0); };
    f["FromReflectedMethod"] = f["FromReflectedField"] = from_reflected;
    f["GetSuperclass"] = [this](Cpu &c) {
        JRef o = get(c.arg(1));
        auto it = o ? supers_.find(o->cls) : supers_.end();
        c.ret(o && o->cls != "java/lang/Object" ? local(klass(it == supers_.end() ? "java/lang/Object" : it->second)) : 0);
    };
    f["IsAssignableFrom"] = [this](Cpu &c) { JRef a = get(c.arg(1)), b = get(c.arg(2)); c.ret(a && b && is_a(a->cls, b->cls)); };
    f["Throw"] = [this](Cpu &c) { t_java.pending = get(c.arg(1)); c.ret(0); };
    f["ThrowNew"] = [this, &rt](Cpu &c) { JRef k = get(c.arg(1)); throw_new(k ? k->cls : "java/lang/Error", rt.read_string(c.arg(2))); c.ret(0); };
    f["ExceptionOccurred"] = [this](Cpu &c) { c.ret(local(t_java.pending)); };
    f["ExceptionCheck"] = [](Cpu &c) { c.ret(t_java.pending ? 1 : 0); };
    f["ExceptionDescribe"] = [&rt](Cpu &c) {
        if (t_java.pending) rt.log("java exception: %s: %s", t_java.pending->cls.c_str(), t_java.pending->text.c_str());
        c.ret(0);
    };
    f["ExceptionClear"] = [](Cpu &c) { t_java.pending = nullptr; c.ret(0); };
    f["FatalError"] = [&rt](Cpu &c) { rt.stop(StopReason::Exit, "the game reported a fatal Java error: " + rt.read_string(c.arg(1))); c.halt(); };
    f["PushLocalFrame"] = [](Cpu &c) { t_java.frames.emplace_back(); c.ret(0); };
    f["PopLocalFrame"] = [this](Cpu &c) {
        JRef keep = get(c.arg(1));
        if (!t_java.frames.empty()) {
            std::vector<uint32_t> gone = std::move(t_java.frames.back());
            t_java.frames.pop_back();
            for (uint32_t x : gone) drop_ref(x);
        }
        c.ret(local(keep));
    };
    f["NewGlobalRef"] = f["NewWeakGlobalRef"] = [this](Cpu &c) { c.ret(global(get(c.arg(1)))); };
    f["NewLocalRef"] = [this](Cpu &c) { c.ret(local(get(c.arg(1)))); };
    f["DeleteGlobalRef"] = f["DeleteWeakGlobalRef"] = [this](Cpu &c) { drop_ref(c.arg(1)); };
    f["DeleteLocalRef"] = [this](Cpu &c) {
        uint32_t r = c.arg(1);
        for (auto fr = t_java.frames.rbegin(); fr != t_java.frames.rend(); ++fr)
            for (size_t i = fr->size(); i-- > 0;)
                if ((*fr)[i] == r) { fr->erase(fr->begin() + static_cast<long>(i)); drop_ref(r); return; }
        if (t_java.frames.empty()) drop_ref(r);  // a thread of the game's own: nothing else frees it
    };
    f["IsSameObject"] = [this](Cpu &c) { c.ret(get(c.arg(1)) == get(c.arg(2)) ? 1 : 0); };
    f["EnsureLocalCapacity"] = [](Cpu &c) { c.ret(0); };
    f["AllocObject"] = [this](Cpu &c) { JRef k = get(c.arg(1)); c.ret(k ? local(instance(k->cls)) : 0); };
    f["GetObjectClass"] = [this](Cpu &c) {
        JRef o = get(c.arg(1));
        c.ret(o ? local(klass(o->kind == JObject::Class ? "java/lang/Class" : o->cls)) : 0);
    };
    f["IsInstanceOf"] = [this](Cpu &c) { JRef o = get(c.arg(1)), k = get(c.arg(2)); c.ret(!o || (k && is_a(o->cls, k->cls)) ? 1 : 0); };
    for (int st = 0; st < 2; st++) for (int fld = 0; fld < 2; fld++) {
        std::string slot = std::string("Get") + (st ? "Static" : "") + (fld ? "FieldID" : "MethodID");
        f[slot] = [this, &rt, st, fld](Cpu &c) {
            JRef k = get(c.arg(1));
            c.ret(k ? member(k->cls, rt.read_string(c.arg(2)), rt.read_string(c.arg(3)), st, fld) : 0);
        };
    }
    // calls
    for (int kind = 0; kind < 4; kind++) {  // virtual, nonvirtual, static, constructor
        for (int t = 0; t < 10; t++) for (int v = 0; v < 3; v++) {
            const char *suffix = v == 0 ? "" : v == 1 ? "V" : "A";
            std::string slot = kind == 0 ? std::string("Call") + kTypes[t] + "Method" + suffix
                             : kind == 1 ? std::string("CallNonvirtual") + kTypes[t] + "Method" + suffix
                             : kind == 2 ? std::string("CallStatic") + kTypes[t] + "Method" + suffix
                                         : std::string("NewObject") + suffix;
            int first = kind == 1 ? 4 : 3;
            bool wide = kTypes[t][0] == 'L' || kTypes[t][0] == 'D';
            f[slot] = [this, first, v, t, wide, kind, &rt](Cpu &c) {
                uint32_t self = kind == 2 || kind == 3 ? 0 : c.arg(1), mid = c.arg(first - 1);
                uint64_t r;
                bool obj = t == 0 && kind != 3;
                if (v == 0) { RegArgs a(c, first); r = invoke(c, self, mid, &a, 0, obj, kind == 3); }
                else if (v == 1) { VaArgs a(rt.mem, c.arg(first)); r = invoke(c, self, mid, &a, 0, obj, kind == 3); }
                else { gaddr jv = c.arg(first); RegArgs a(c, first); r = invoke(c, self, mid, &a, jv, obj, kind == 3); }
                if (wide && kind != 3) c.ret64(r);
                else c.ret(static_cast<uint32_t>(r));
            };
        }
    }
    // fields
    for (int st = 0; st < 2; st++) for (int t = 0; t < 9; t++) for (int set = 0; set < 2; set++) {
        std::string slot = std::string(set ? "Set" : "Get") + (st ? "Static" : "") + kTypes[t] + "Field";
        bool wide = kTypes[t][0] == 'L' || kTypes[t][0] == 'D';
        f[slot] = [this, &rt, st, t, set, wide](Cpu &c) {
            JRef o = get(c.arg(1));
            uint32_t mid = c.arg(2);
            Member m;
            {
                std::lock_guard<std::mutex> lk(mx_);
                uint32_t i = (mid - kMemberBase) / 4;
                if (mid < kMemberBase || i >= members_.size()) { c.ret64(0); return; }
                m = members_[i];
            }
            std::string key = st ? short_name(m.cls) + "." + m.name : m.name;
            std::map<std::string, uint64_t> *num = st ? &static_num : o ? &o->num : nullptr;
            std::map<std::string, JRef> *obj = st ? &static_obj : o ? &o->obj : nullptr;
            if (!num) { c.ret64(0); return; }
            if (set) {
                if (t == 0) (*obj)[key] = get(c.arg(3));
                else (*num)[key] = wide ? c.arg64(4) : c.arg(3);
                return;
            }
            if (t == 0) {
                auto it = obj->find(key);
                if (it == obj->end()) {
                    warn_once("java: field " + m.cls + "." + m.name + " isn't provided; the game gets null");
                    c.ret(0);
                } else c.ret(local(it->second));
                return;
            }
            auto it = num->find(key);
            if (it == num->end()) warn_once("java: field " + m.cls + "." + m.name + " isn't provided; the game gets 0");
            uint64_t v = it == num->end() ? 0 : it->second;
            if (rt.trace_calls) rt.log("java: field %s.%s = %lld", m.cls.c_str(), m.name.c_str(), static_cast<long long>(v));
            if (wide) c.ret64(v); else c.ret(static_cast<uint32_t>(v));
        };
    }
    // strings
    f["NewStringUTF"] = [this, &rt](Cpu &c) { c.ret(c.arg(1) ? local(string(rt.read_string(c.arg(1)))) : 0); };
    f["NewString"] = [this, &rt](Cpu &c) { c.ret(local(string(to8(rt.mem.ptr<char16_t>(c.arg(1)), c.arg(2))))); };
    f["GetStringUTFLength"] = [this](Cpu &c) { JRef o = get(c.arg(1)); c.ret(o ? static_cast<uint32_t>(o->text.size()) : 0); };
    f["GetStringLength"] = [this](Cpu &c) { JRef o = get(c.arg(1)); c.ret(o ? static_cast<uint32_t>(to16(o->text).size()) : 0); };
    f["GetStringUTFChars"] = [this, &rt](Cpu &c) {
        JRef o = get(c.arg(1));
        if (c.arg(2)) rt.mem.host(c.arg(2))[0] = 1;
        c.ret(o ? rt.strdup(o->text) : 0);
    };
    f["GetStringChars"] = f["GetStringCritical"] = [this, &rt](Cpu &c) {
        JRef o = get(c.arg(1));
        if (c.arg(2)) rt.mem.host(c.arg(2))[0] = 1;
        if (!o) { c.ret(0); return; }
        std::u16string s = to16(o->text);
        gaddr p = rt.malloc(static_cast<uint32_t>(s.size() * 2 + 2));
        std::memcpy(rt.mem.host(p), s.c_str(), s.size() * 2 + 2);
        c.ret(p);
    };
    f["ReleaseStringUTFChars"] = f["ReleaseStringChars"] = f["ReleaseStringCritical"] = [&rt](Cpu &c) { rt.free(c.arg(2)); };
    f["GetStringUTFRegion"] = [this, &rt](Cpu &c) {
        JRef o = get(c.arg(1));
        if (!o) return;
        std::u16string s = to16(o->text).substr(c.arg(2), c.arg(3));
        std::string u = to8(s.data(), s.size());
        std::memcpy(rt.mem.host(c.arg(4)), u.c_str(), u.size() + 1);
    };
    f["GetStringRegion"] = [this, &rt](Cpu &c) {
        JRef o = get(c.arg(1));
        if (!o) return;
        std::u16string s = to16(o->text).substr(c.arg(2), c.arg(3));
        std::memcpy(rt.mem.host(c.arg(4)), s.data(), s.size() * 2);
    };
    // arrays
    f["GetArrayLength"] = [this](Cpu &c) {
        JRef o = get(c.arg(1));
        c.ret(!o ? 0 : o->kind == JObject::ObjectArray ? static_cast<uint32_t>(o->items.size()) : o->length);
    };
    f["NewObjectArray"] = [this](Cpu &c) {
        auto o = std::make_shared<JObject>();
        o->kind = JObject::ObjectArray;
        JRef k = get(c.arg(2));
        o->cls = "[L" + (k ? k->cls : std::string("java/lang/Object")) + ";";
        o->items.assign(c.arg(1), get(c.arg(3)));
        c.ret(local(o));
    };
    f["GetObjectArrayElement"] = [this](Cpu &c) { JRef o = get(c.arg(1)); c.ret(o && c.arg(2) < o->items.size() ? local(o->items[c.arg(2)]) : 0); };
    f["SetObjectArrayElement"] = [this](Cpu &c) { JRef o = get(c.arg(1)); if (o && c.arg(2) < o->items.size()) o->items[c.arg(2)] = get(c.arg(3)); };
    for (int p = 0; p < 8; p++) {
        std::string t = kPrims[p];
        uint32_t esz = kPrimSize[p];
        std::string cls = std::string("[") + kPrimSig[p];
        f["New" + t + "Array"] = [this, &rt, esz, cls](Cpu &c) { c.ret(local(array(rt, c.arg(1), esz, cls.c_str()))); };
        f["Get" + t + "ArrayElements"] = [this, &rt](Cpu &c) { JRef o = get(c.arg(1)); if (c.arg(2)) rt.mem.host(c.arg(2))[0] = 0; c.ret(o ? o->data : 0); };
        f["Release" + t + "ArrayElements"] = [](Cpu &) {};
        f["Get" + t + "ArrayRegion"] = [this, &rt, esz](Cpu &c) {
            JRef o = get(c.arg(1));
            if (o && c.arg(2) + c.arg(3) <= o->length) std::memcpy(rt.mem.host(c.arg(4)), rt.mem.host(o->data + c.arg(2) * esz), c.arg(3) * esz);
        };
        f["Set" + t + "ArrayRegion"] = [this, &rt, esz](Cpu &c) {
            JRef o = get(c.arg(1));
            if (o && c.arg(2) + c.arg(3) <= o->length) std::memcpy(rt.mem.host(o->data + c.arg(2) * esz), rt.mem.host(c.arg(4)), c.arg(3) * esz);
        };
    }
    f["GetPrimitiveArrayCritical"] = f["GetByteArrayElements"];
    f["ReleasePrimitiveArrayCritical"] = [](Cpu &) {};
    f["NewDirectByteBuffer"] = [this](Cpu &c) {
        auto o = std::make_shared<JObject>();
        o->kind = JObject::Buffer;
        o->cls = "java/nio/ByteBuffer";
        o->data = c.arg(1);
        o->length = c.arg(2);
        o->elem = 1;
        c.ret(local(o));
    };
    f["GetDirectBufferAddress"] = [this](Cpu &c) { JRef o = get(c.arg(1)); c.ret(o ? o->data : 0); };
    f["GetDirectBufferCapacity"] = [this](Cpu &c) { JRef o = get(c.arg(1)); c.ret64(o ? o->length : ~0ull); };
    f["GetObjectRefType"] = [](Cpu &c) { c.ret(1); };
    // natives, monitors, VM
    f["RegisterNatives"] = [this, &rt](Cpu &c) {
        JRef k = get(c.arg(1));
        for (uint32_t i = 0; k && i < c.arg(3); i++) {
            gaddr e = c.arg(2) + 12 * i;
            std::string n = rt.read_string(rt.mem.read32(e));
            natives_[short_name(k->cls) + "." + n] = rt.mem.read32(e + 8);
            native_sigs_[short_name(k->cls) + "." + n] = rt.read_string(rt.mem.read32(e + 4));
        }
        c.ret(0);
    };
    f["UnregisterNatives"] = f["MonitorEnter"] = f["MonitorExit"] = [](Cpu &c) { c.ret(0); };
    f["GetJavaVM"] = [this, &rt](Cpu &c) { rt.mem.write32(c.arg(1), vm_); c.ret(0); };

    for (size_t i = 0; i < names.size(); i++) {
        std::string slot = names[i], thunk = "JNI." + slot;
        auto it = f.find(slot);
        rt.def(thunk, it != f.end() ? it->second : HostFn([this, slot](Cpu &c) { warn_once("JNI " + slot + " isn't provided"); c.ret(0); }));
        rt.mem.write32(table + 4 * static_cast<uint32_t>(i), rt.thunks.function(thunk, true));
    }
    vm_ = rt.malloc(4 + 4 * 8);
    rt.mem.write32(vm_, vm_ + 4);
    const char *vn[] = {"reserved0", "reserved1", "reserved2", "DestroyJavaVM", "AttachCurrentThread", "DetachCurrentThread", "GetEnv", "AttachCurrentThreadAsDaemon"};
    for (uint32_t i = 0; i < 8; i++) {
        bool gives_env = i == 4 || i == 6 || i == 7;
        std::string n = std::string("JVM.") + vn[i];
        rt.def(n, [this, gives_env, &rt](Cpu &c) { if (gives_env && c.arg(1)) rt.mem.write32(c.arg(1), env_); c.ret(0); });
        rt.mem.write32(vm_ + 4 + 4 * i, rt.thunks.function(n, true));
    }
}

}  // namespace po
