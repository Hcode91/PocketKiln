// Plays the part of a game (the calls Unity makes, in its order) against the stand-in headset, on a computer:
//   g++ -std=c++17 -I../runtime headset.cpp ../runtime/*.cpp -lEGL -lGLESv2 -ldl -o headset && ./headset
#include "controls.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <vulkan/vulkan.h>
#define XR_USE_GRAPHICS_API_OPENGL_ES
#define XR_USE_PLATFORM_EGL
#include "openxr/openxr.h"
#include "openxr/openxr_platform.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
void kilnTestWindow(void *); vr::Controls &kilnTestControls(); uint64_t kilnTestFrames();
static unsigned char px[8][4]; static int pw, ph;
void kilnTestPicture(int w, int h) { pw = w; ph = h; int at[8][2] = {{w / 4, h / 4}, {w * 3 / 4, h / 4}, {w / 4, h * 3 / 4}, {w * 3 / 4, h * 3 / 4}, {w / 2, h / 2}, {2, 2}, {w - 3, h - 3}, {w / 2, h * 9 / 10}}; for (int i = 0; i < 8; ++i) glReadPixels(at[i][0], at[i][1], 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px[i]); }
void kilnTestVulkan(VkPhysicalDevice, VkDevice, VkQueue, uint32_t, VkImage, VkFormat, int, int) {}   // vulkan.cpp is that one's test
static int bad = 0;
static void check(bool ok, const char *w) { printf("%s %s\n", ok ? "ok  " : "FAIL", w); bad += !ok; }
#define FN(n) PFN_xr##n n = nullptr; xrGetInstanceProcAddr(inst, "xr" #n, (PFN_xrVoidFunction *)&n); if (!n) check(false, "function xr" #n)
static XrPosef I{{0, 0, 0, 1}, {0, 0, 0}};

int main() {
    EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr); eglInitialize(d, nullptr, nullptr); eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint ca[]{EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE}, xa[]{EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE}, pa[]{EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    EGLConfig cfg; EGLint n; eglChooseConfig(d, ca, &cfg, 1, &n); EGLContext c = eglCreateContext(d, cfg, nullptr, xa); EGLSurface own = eglCreatePbufferSurface(d, cfg, pa); eglMakeCurrent(d, own, own, c);
    XrInstance inst = XR_NULL_HANDLE; const char *vk = "XR_KHR_vulkan_enable", *gl = "XR_KHR_opengl_es_enable";
    XrInstanceCreateInfo ii{XR_TYPE_INSTANCE_CREATE_INFO}; strcpy(ii.applicationInfo.applicationName, "test"); ii.applicationInfo.apiVersion = XR_CURRENT_API_VERSION; ii.enabledExtensionCount = 1;
    ii.enabledExtensionNames = &vk; check(xrCreateInstance(&ii, &inst) == XR_ERROR_EXTENSION_NOT_PRESENT, "a Vulkan game is told there's no Vulkan");
    ii.enabledExtensionNames = &gl; check(xrCreateInstance(&ii, &inst) == XR_SUCCESS, "an OpenGL ES game finds a headset");
    XrSystemGetInfo gi{XR_TYPE_SYSTEM_GET_INFO}; gi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY; XrSystemId id; xrGetSystem(inst, &gi, &id);
    FN(GetOpenGLESGraphicsRequirementsKHR); XrGraphicsRequirementsOpenGLESKHR rq{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR}; GetOpenGLESGraphicsRequirementsKHR(inst, id, &rq);
    XrGraphicsBindingEGLMNDX gb{XR_TYPE_GRAPHICS_BINDING_EGL_MNDX}; gb.display = d; gb.config = cfg; gb.context = c;
    XrSessionCreateInfo si{XR_TYPE_SESSION_CREATE_INFO, &gb}; si.systemId = id; XrSession s; check(xrCreateSession(inst, &si, &s) == XR_SUCCESS, "session");
    // controls, as Unity's Touch profile makes them
    auto path = [&](const char *p) { XrPath x; xrStringToPath(inst, p, &x); return x; };
    XrActionSetCreateInfo as{XR_TYPE_ACTION_SET_CREATE_INFO}; strcpy(as.actionSetName, "a"); XrActionSet set; xrCreateActionSet(inst, &as, &set);
    XrPath hands[2]{path("/user/hand/left"), path("/user/hand/right")};
    auto act = [&](XrActionType t, const char *nm) { XrActionCreateInfo ai{XR_TYPE_ACTION_CREATE_INFO}; ai.actionType = t; strcpy(ai.actionName, nm); ai.countSubactionPaths = 2; ai.subactionPaths = hands; XrAction a; xrCreateAction(set, &ai, &a); return a; };
    XrAction stick = act(XR_ACTION_TYPE_VECTOR2F_INPUT, "stick"), grip = act(XR_ACTION_TYPE_FLOAT_INPUT, "grip"), trig = act(XR_ACTION_TYPE_BOOLEAN_INPUT, "trig"), aBtn = act(XR_ACTION_TYPE_BOOLEAN_INPUT, "a"), dev = act(XR_ACTION_TYPE_POSE_INPUT, "dev"), ptr = act(XR_ACTION_TYPE_POSE_INPUT, "ptr");
    std::vector<XrActionSuggestedBinding> sb; for (const char *h : {"/user/hand/left/", "/user/hand/right/"}) { std::string p = h; for (auto &[a, q] : std::vector<std::pair<XrAction, const char *>>{{stick, "input/thumbstick"}, {grip, "input/squeeze/value"}, {trig, "input/trigger/value"}, {dev, "input/grip/pose"}, {ptr, "input/aim/pose"}}) sb.push_back({a, path((p + q).c_str())}); }
    sb.push_back({aBtn, path("/user/hand/right/input/a/click")}); sb.push_back({aBtn, path("/user/hand/left/input/x/click")});
    XrInteractionProfileSuggestedBinding pb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING}; pb.interactionProfile = path("/interaction_profiles/oculus/touch_controller"); pb.countSuggestedBindings = sb.size(); pb.suggestedBindings = sb.data(); xrSuggestInteractionProfileBindings(inst, &pb);
    XrSpace sp[2][2]; for (int h = 0; h < 2; ++h) for (int k = 0; k < 2; ++k) { XrActionSpaceCreateInfo ac{XR_TYPE_ACTION_SPACE_CREATE_INFO}; ac.action = k ? ptr : dev; ac.subactionPath = hands[h]; ac.poseInActionSpace = I; xrCreateActionSpace(s, &ac, &sp[h][k]); }
    XrSessionActionSetsAttachInfo at{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO}; at.countActionSets = 1; at.actionSets = &set; check(xrAttachSessionActionSets(s, &at) == XR_SUCCESS, "controls attached");
    XrInteractionProfileState ps{XR_TYPE_INTERACTION_PROFILE_STATE}; xrGetCurrentInteractionProfile(s, hands[1], &ps); check(ps.interactionProfile == pb.interactionProfile, "it's a Touch controller");
    // states
    std::vector<XrSessionState> seen; bool prof = false;
    auto poll = [&] { for (;;) { XrEventDataBuffer e{XR_TYPE_EVENT_DATA_BUFFER}; if (xrPollEvent(inst, &e) != XR_SUCCESS) break; if (e.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) seen.push_back(((XrEventDataSessionStateChanged *)&e)->state); if (e.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) prof = true; } };
    poll(); check(!seen.empty() && seen.back() == XR_SESSION_STATE_READY && prof, "told it's ready, and which controllers");
    XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO}; bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO; xrBeginSession(s, &bi); poll(); check(seen.back() == XR_SESSION_STATE_FOCUSED, "focused");
    XrViewConfigurationView vv[2]{{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}}; uint32_t cnt; xrEnumerateViewConfigurationViews(inst, id, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &cnt, vv);
    int W = vv[0].recommendedImageRectWidth, H = vv[0].recommendedImageRectHeight; printf("     picture %dx%d\n", W, H); check(cnt == 2 && W > H * 2 && H >= 1000, "the picture has the screen's shape");
    int win[2] = {1170, 540}; kilnTestWindow(win);
    XrReferenceSpaceCreateInfo ri{XR_TYPE_REFERENCE_SPACE_CREATE_INFO}; ri.poseInReferenceSpace = I; XrSpace stage, local, view; ri.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE; xrCreateReferenceSpace(s, &ri, &stage); ri.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL; xrCreateReferenceSpace(s, &ri, &local); ri.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW; xrCreateReferenceSpace(s, &ri, &view);
    vr::Controls &ctl = kilnTestControls();
    for (int layers = 1; layers <= 2; ++layers) for (GLenum fmt : {GL_SRGB8_ALPHA8, GL_RGBA8}) {
        XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO}; ci.format = fmt; ci.sampleCount = 1; ci.width = W; ci.height = H; ci.faceCount = 1; ci.arraySize = layers; ci.mipCount = 1; ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        XrSwapchain sc; check(xrCreateSwapchain(s, &ci, &sc) == XR_SUCCESS, "pictures to draw into"); uint32_t ic; xrEnumerateSwapchainImages(sc, 0, &ic, nullptr); std::vector<XrSwapchainImageOpenGLESKHR> im(ic, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR}); xrEnumerateSwapchainImages(sc, ic, &ic, (XrSwapchainImageBaseHeader *)im.data());
        ctl.release(); ctl.move(.5f, 1); ctl.press(vr::BTN_A, true); ctl.press(vr::GRIP_L, true); uint64_t before = kilnTestFrames();
        for (int f = 0; f < 5; ++f) {
            XrFrameState fs{XR_TYPE_FRAME_STATE}; xrWaitFrame(s, nullptr, &fs); xrBeginFrame(s, nullptr); XrActiveActionSet aa{set, 0}; XrActionsSyncInfo sy{XR_TYPE_ACTIONS_SYNC_INFO}; sy.countActiveActionSets = 1; sy.activeActionSets = &aa; xrSyncActions(s, &sy);
            uint32_t i; xrAcquireSwapchainImage(sc, nullptr, &i); GLuint fb; glGenFramebuffers(1, &fb); glBindFramebuffer(GL_FRAMEBUFFER, fb);
            if (layers > 1) glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, im[i].image, 0, 0); else glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, im[i].image, 0);
            glEnable(GL_SCISSOR_TEST); auto box = [&](int x, int y, float r, float g, float b) { glScissor(x * W / 2, y * H / 2, W / 2, H / 2); glClearColor(r, g, b, 1); glClear(GL_COLOR_BUFFER_BIT); }; float mid = fmt == GL_SRGB8_ALPHA8 ? .2140f : .5f; box(0, 0, 1, 0, 0); box(1, 0, 0, 1, 0); box(0, 1, 0, 0, 1); box(1, 1, mid, mid, mid);
            glScissor(3, 4, 5, 6); glViewport(1, 2, 3, 4); glDepthMask(1); glEnable(GL_BLEND);
            xrWaitSwapchainImage(sc, nullptr); xrReleaseSwapchainImage(sc, nullptr);
            XrView vw[2]{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}; XrViewState vs{XR_TYPE_VIEW_STATE}; XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO}; li.space = stage; li.displayTime = fs.predictedDisplayTime; xrLocateViews(s, &li, &vs, 2, &cnt, vw);
            XrCompositionLayerProjectionView pv[2]; for (int e = 0; e < 2; ++e) pv[e] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW, nullptr, vw[e].pose, vw[e].fov, {sc, {{0, 0}, {W, H}}, uint32_t(layers > 1 ? e : 0)}};
            XrCompositionLayerProjection pl{XR_TYPE_COMPOSITION_LAYER_PROJECTION, nullptr, 0, stage, 2, pv}; const XrCompositionLayerBaseHeader *ls[]{(XrCompositionLayerBaseHeader *)&pl}; XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO, nullptr, fs.predictedDisplayTime, XR_ENVIRONMENT_BLEND_MODE_OPAQUE, 1, ls};
            check(xrEndFrame(s, &ei) == XR_SUCCESS, "frame"); GLint sb[4], vp[4], fbNow; glGetIntegerv(GL_SCISSOR_BOX, sb); glGetIntegerv(GL_VIEWPORT, vp); glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbNow);
            check(sb[0] == 3 && vp[2] == 3 && fbNow == (GLint)fb && glIsEnabled(GL_SCISSOR_TEST) && glIsEnabled(GL_BLEND) && eglGetCurrentSurface(EGL_DRAW) == own && !glGetError(), "the game's drawing state is as it left it"); glDeleteFramebuffers(1, &fb);
        }
        check(kilnTestFrames() == before + 5, "every picture was shown");
        check(px[0][0] > 250 && px[0][1] < 5 && px[1][1] > 250 && px[2][2] > 250 && abs(px[3][0] - 128) < 4 && px[5][0] > 250 && abs(px[6][0] - 128) < 4, "right way up, right way round, right brightness"); printf("     grey %d at %dx%d\n", px[3][0], pw, ph);
        XrActionStateGetInfo q{XR_TYPE_ACTION_STATE_GET_INFO}; q.action = stick; q.subactionPath = hands[0]; XrActionStateVector2f v2{XR_TYPE_ACTION_STATE_VECTOR2F}; xrGetActionStateVector2f(s, &q, &v2); check(v2.isActive && v2.currentState.y == 1 && v2.currentState.x == .5f, "stick");
        q.action = aBtn; q.subactionPath = hands[1]; XrActionStateBoolean b{XR_TYPE_ACTION_STATE_BOOLEAN}; xrGetActionStateBoolean(s, &q, &b); bool a = b.currentState; q.subactionPath = hands[0]; xrGetActionStateBoolean(s, &q, &b); check(a && !b.currentState, "A is on the right hand only");
        q.action = grip; XrActionStateFloat fl{XR_TYPE_ACTION_STATE_FLOAT}; xrGetActionStateFloat(s, &q, &fl); float left = fl.currentState; q.subactionPath = hands[1]; xrGetActionStateFloat(s, &q, &fl); check(left == 1 && fl.currentState == 0, "grip");
        xrDestroySwapchain(sc);
    }
    XrSpaceVelocity ve{XR_TYPE_SPACE_VELOCITY}; XrSpaceLocation lo{XR_TYPE_SPACE_LOCATION, &ve}; xrLocateSpace(view, stage, 1, &lo); check(std::fabs(lo.pose.position.y - 1.6f) < 1e-4f, "eyes 1.6 m above the floor"); xrLocateSpace(view, local, 1, &lo); check(std::fabs(lo.pose.position.y) < 1e-4f, "and at 0 from eye level");
    ctl.look(1.5707963f, 0); XrFrameState fs{XR_TYPE_FRAME_STATE}; for (int i = 0; i < 30; ++i) xrWaitFrame(s, nullptr, &fs); xrLocateSpace(sp[1][1], view, 1, &lo); check(lo.locationFlags == 15 && lo.pose.position.z < -.3f && lo.pose.position.x > .1f, "the right hand turns with the head"); xrLocateSpace(sp[1][1], stage, 1, &lo); check(lo.pose.position.x < -.3f, "to the left"); check(ve.velocityFlags == 3, "with a speed");
    // a sign in the world, drawn over the picture (a quad layer): 1 m wide, 2 m ahead
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO}; ci.format = GL_RGBA8; ci.sampleCount = ci.faceCount = ci.arraySize = ci.mipCount = 1; ci.width = ci.height = 64; XrSwapchain sc; xrCreateSwapchain(s, &ci, &sc); uint32_t i, ic; XrSwapchainImageOpenGLESKHR im[3]{{XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR}}; xrEnumerateSwapchainImages(sc, 3, &ic, (XrSwapchainImageBaseHeader *)im); xrAcquireSwapchainImage(sc, nullptr, &i); GLuint fb; glGenFramebuffers(1, &fb); glBindFramebuffer(GL_FRAMEBUFFER, fb); glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, im[i].image, 0); glDisable(GL_SCISSOR_TEST); glClearColor(1, 1, 0, 1); glClear(GL_COLOR_BUFFER_BIT); xrReleaseSwapchainImage(sc, nullptr);
    XrCompositionLayerQuad ql{XR_TYPE_COMPOSITION_LAYER_QUAD, nullptr, 0, view, XR_EYE_VISIBILITY_BOTH, {sc, {{0, 0}, {64, 64}}, 0}, {{0, 0, 0, 1}, {0, 0, -2}}, {1, 1}}; const XrCompositionLayerBaseHeader *ls[]{(XrCompositionLayerBaseHeader *)&ql}; XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO, nullptr, 1, XR_ENVIRONMENT_BLEND_MODE_OPAQUE, 1, ls}; xrEndFrame(s, &ei); check(px[4][0] > 250 && px[4][1] > 250 && px[0][0] < 5 && px[7][0] < 5, "a sign hangs in the middle, its own size");
    int win2[2] = {640, 300}; kilnTestWindow(win2); xrEndFrame(s, &ei); check(pw == 640, "a new screen is taken up"); uint64_t k = kilnTestFrames(); kilnTestWindow(nullptr); check(xrEndFrame(s, &ei) == XR_SUCCESS && kilnTestFrames() == k, "no screen: nothing is shown, the game goes on");
    xrRequestExitSession(s); poll(); check(seen.back() == XR_SESSION_STATE_STOPPING, "asked to stop"); xrEndSession(s); poll(); check(seen.back() == XR_SESSION_STATE_EXITING, "gone"); xrDestroySession(s); xrDestroyInstance(inst);
    return bad;
}
