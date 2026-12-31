// PocketKiln – the Java side of Android as a game's 32-bit native code sees it (JNI), with real objects: strings,
// arrays, classes, instances with fields, references that are freed, exceptions, reflection and RegisterNatives.
// Nothing here runs Java code: methods are answered by host code registered with on().
#pragma once
#include "abi.h"

#include <functional>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace po {

struct JObject;
using JRef = std::shared_ptr<JObject>;

struct JObject {
    enum Kind { Instance, String, Array, ObjectArray, Class, Method, Buffer } kind = Instance;
    std::string cls;                      // its class ("java/lang/String"); for Class: the class it stands for
    std::string text;                     // String (UTF-8)
    gaddr data = 0;                       // Array, Buffer: contents in the game's memory
    uint32_t length = 0, elem = 0;
    bool own_data = false;
    std::vector<JRef> items;              // ObjectArray
    std::map<std::string, uint64_t> num;  // fields and other numbers
    std::map<std::string, JRef> obj;
    uint32_t member = 0;                  // Method: the method or field id
    Runtime *rt = nullptr;
    ~JObject();
};

class JavaWorld;

struct JCall {
    JavaWorld &java;
    Cpu &cpu;
    std::string cls, name, sig;
    JRef self;                      // null for static methods
    std::vector<uint64_t> n;        // numbers (float as float bits, long and double as 64 bits)
    std::vector<JRef> o;            // objects, same positions as n
    JRef ret;                       // set this to return an object
    std::string str(size_t i) const { return i < o.size() && o[i] ? o[i]->text : std::string(); }
    int32_t i(size_t k) const { return k < n.size() ? static_cast<int32_t>(n[k]) : 0; }
    float f(size_t k) const;
    uint64_t string(const std::string &s);
};
using JFn = std::function<uint64_t(JCall &)>;

class JavaWorld {
public:
    explicit JavaWorld(Runtime &rt);
    gaddr env() const { return env_; }
    gaddr vm() const { return vm_; }
    Runtime &rt() { return rt_; }

    // Answer a method: "UnityPlayer.kill" (short class name) or "getPackageName" (any class).
    void on(const std::string &name, JFn fn) { methods_[name] = std::move(fn); }
    // Classes FindClass knows (slashes). Others raise ClassNotFoundException, as on a phone without them.
    std::set<std::string> known_classes;
    void set_super(const std::string &cls, const std::string &super) { supers_[cls] = super; }
    // Static fields: "Build$VERSION.SDK_INT".
    std::map<std::string, uint64_t> static_num;
    std::map<std::string, JRef> static_obj;

    JRef string(const std::string &s);
    JRef instance(const std::string &cls);
    JRef klass(const std::string &name);
    JRef bytes(uint32_t length);
    JRef ints(const std::vector<int32_t> &v);
    JRef buffer(uint32_t length);

    // References. A local one lives until the native method that got it returns.
    uint32_t local(const JRef &o);
    uint32_t global(const JRef &o);
    JRef get(uint32_t ref);

    // Call a native method the game registered (or exports): args as 32-bit words after env and this.
    bool has_native(const std::string &cls, const std::string &name);
    std::string native_sig(const std::string &cls, const std::string &name);  // as registered, "(II)V"
    uint64_t call_native(Cpu &c, const std::string &cls, const std::string &name, const JRef &self,
                         const std::vector<uint32_t> &args, JRef *object = nullptr);  // object: what it returned, if that is one
    uint32_t reflect(const std::string &cls, const std::string &name, const std::string &sig, bool st, bool field) { return member(cls, name, sig, st, field); }
    // Call a method of an object whose Java interface the game's scripts implement (ReflectionHelper's proxies).
    void run_proxy(Cpu &c, const JRef &proxy, const std::string &method, const std::vector<JRef> &args = {});
    void throw_new(const std::string &cls, const std::string &msg);

private:
    struct Member { std::string cls, name, sig; bool is_static, is_field; };
    Runtime &rt_;
    gaddr env_ = 0, vm_ = 0;
    std::mutex mx_;
    std::vector<JRef> refs_;
    std::vector<uint32_t> free_refs_;
    std::unordered_map<std::string, JRef> classes_;
    std::vector<Member> members_;
    std::unordered_map<std::string, uint32_t> member_index_;
    std::unordered_map<std::string, JFn> methods_;
    std::map<std::string, std::string> supers_;
    std::map<std::string, gaddr> natives_;
    std::map<std::string, std::string> native_sigs_;
    std::map<gaddr, gaddr> chars_;  // copies handed out by GetString…Chars
    std::set<std::string> warned_;

    uint32_t add_ref(const JRef &o);
    void drop_ref(uint32_t ref);
    uint32_t member(const std::string &cls, const std::string &name, const std::string &sig, bool st, bool field);
    uint64_t invoke(Cpu &c, uint32_t self, uint32_t mid, ArgSource *src, gaddr jvalues, bool want_object, bool ctor);
    bool is_a(std::string cls, const std::string &want);
    void warn_once(const std::string &what);
    void install_table();
    friend struct JniTable;
};

}  // namespace po
