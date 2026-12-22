// PocketKiln runtime - Direct3D 8, on top of the Direct3D 9 renderer (included at the end of rt_d3d9.cpp).
// First needed by GameMaker 8.1's runner (Power Star Frenzy: Star Archives).
//
// Direct3D 8's objects are Direct3D 9's with a few methods missing, a few with one argument fewer (no swap chain
// number, no shared handle, no multisample quality) and a handful of its own (CopyRects, state block tokens, vertex
// shader handles that are FVF codes, sampler settings among the texture stage states). A program uses one or the
// other, so Direct3DCreate8 swaps the method tables of the renderer's objects for Direct3D 8's layouts before the
// first object is made; each method that differs rearranges its arguments and calls the Direct3D 9 one.
// SPDX-License-Identifier: MIT

#define A(n) arg(c, n)

// Calls a Direct3D 9 method with its own argument list (on the guest stack, below the caller's) and returns its result
static uint32_t d8_call(KCpu* c, HostFn fn, std::initializer_list<uint32_t> args) {
    uint32_t save = c->esp;
    c->esp -= 4 + 4 * (uint32_t)args.size();
    wr32(c->esp, 0);
    uint32_t k = 0;
    for (uint32_t a : args) wr32(c->esp + 4 + 4 * k++, a);
    fn(c);
    c->esp = save;
    return c->eax;
}
// a few words of guest memory for the structures that differ (one call at a time uses them)
static uint32_t d8_tmp() {
    static uint32_t p = 0;
    if (!p) p = galloc(512, true);
    return p;
}

// ---- IDirect3D8
static void D8_GetAdapterIdentifier(KCpu* c) {   // (this, adapter, flags, D3DADAPTER_IDENTIFIER8*)
    uint32_t p = A(3);
    memset(KMEM + p, 0, 1068);
    gputs(p, "pocketkiln.dll");
    gputs(p + 512, "PocketKiln OpenGL ES Renderer");
    wr32(p + 1024, 0x00080012); wr32(p + 1028, 0x00060001);   // DriverVersion
    wr32(p + 1032, 0x10DE); wr32(p + 1036, 0x0402);           // VendorId, DeviceId
    wr32(p + 1048, 0x504B4C4E); wr16(p + 1052, 0x0001); wr16(p + 1054, 0x4B49);   // DeviceIdentifier, as Direct3D 9's
    { static const uint8_t d4[8] = {0x4C, 0x4E, 0x50, 0x4F, 0x43, 0x4B, 0x45, 0x54}; for (int k = 0; k < 8; ++k) wr8(p + 1056 + k, d4[k]); }
    ret(c, 4, 0);
}
static void D8_GetAdapterModeCount(KCpu* c) { ret(c, 2, mode_count()); }
static void D8_EnumAdapterModes(KCpu* c) {   // (this, adapter, mode, D3DDISPLAYMODE*)
    uint32_t m = A(2), p = A(3);
    if (m >= mode_count()) { ret(c, 4, D3DERR_INVALIDCALL); return; }
    wr32(p, m < 8 ? k_modes[m][0] : g_fill_w); wr32(p + 4, m < 8 ? k_modes[m][1] : g_fill_h); wr32(p + 8, 60); wr32(p + 12, F_X8R8G8B8);
    ret(c, 4, 0);
}
static void D8_CheckDeviceMultiSampleType(KCpu* c) { ret(c, 6, A(5) == 0 ? 0 : D3DERR_NOTAVAILABLE); }
// D3DCAPS8 is the first 212 bytes of D3DCAPS9
static void d8_caps(uint32_t out) {
    uint32_t t = d8_tmp();
    memset(KMEM + t, 0, 512);
    fill_caps(t);
    memcpy(KMEM + out, KMEM + t, 212);
}
static void D8_GetDeviceCaps(KCpu* c) { d8_caps(A(3)); ret(c, 4, 0); }
// D3DPRESENT_PARAMETERS: Direct3D 9 added MultiSampleQuality after MultiSampleType
static void d8_pp_to_9(uint32_t pp8, uint32_t pp9) {
    for (int k = 0; k < 5; ++k) wr32(pp9 + 4 * k, rd32(pp8 + 4 * k));
    wr32(pp9 + 20, 0);
    for (int k = 5; k < 13; ++k) wr32(pp9 + 4 * (k + 1), rd32(pp8 + 4 * k));
}
static void d8_pp_from_9(uint32_t pp9, uint32_t pp8) {
    for (int k = 0; k < 5; ++k) wr32(pp8 + 4 * k, rd32(pp9 + 4 * k));
    for (int k = 5; k < 13; ++k) wr32(pp8 + 4 * k, rd32(pp9 + 4 * (k + 1)));
}
static void D8_CreateDevice(KCpu* c) {   // (this, adapter, type, focus window, flags, present parameters, device**)
    uint32_t pp9 = d8_tmp() + 256;
    d8_pp_to_9(A(5), pp9);
    uint32_t r = d8_call(c, D3D9_CreateDevice, {A(0), A(1), A(2), A(3), A(4), pp9, A(6)});
    d8_pp_from_9(pp9, A(5));
    ret(c, 7, r);
}

// ---- IDirect3DDevice8
static uint32_t g_d8_base_vertex = 0;   // SetIndices' second argument: added to the indices of indexed draws

static void D8Dev_GetDeviceCaps(KCpu* c) { d8_caps(A(1)); ret(c, 2, 0); }
static void D8Dev_GetDisplayMode(KCpu* c) { ret(c, 2, d8_call(c, Dev_GetDisplayMode, {A(0), 0, A(1)})); }
static void D8Dev_Reset(KCpu* c) {
    uint32_t pp9 = d8_tmp() + 256;
    d8_pp_to_9(A(1), pp9);
    uint32_t r = d8_call(c, Dev_Reset, {A(0), pp9});
    d8_pp_from_9(pp9, A(1));
    ret(c, 2, r);
}
static void D8Dev_GetBackBuffer(KCpu* c) { ret(c, 4, d8_call(c, Dev_GetBackBuffer, {A(0), 0, A(1), A(2), A(3)})); }
static void D8Dev_GetRasterStatus(KCpu* c) { wr32(A(1), 0); wr32(A(1) + 4, 0); ret(c, 2, 0); }
static void D8Dev_SetGammaRamp(KCpu* c) { d8_call(c, Dev_SetGammaRamp, {A(0), 0, A(1), A(2)}); ret(c, 3, 0); }
static void D8Dev_GetGammaRamp(KCpu* c) { d8_call(c, Dev_GetGammaRamp, {A(0), 0, A(1)}); ret(c, 2, 0); }
static void D8Dev_CreateTexture(KCpu* c) {
    ret(c, 8, d8_call(c, Dev_CreateTexture, {A(0), A(1), A(2), A(3), A(4), A(5), A(6), A(7), 0}));
}
static void D8Dev_CreateVolumeTexture(KCpu* c) {
    ret(c, 9, d8_call(c, Dev_CreateVolumeTexture, {A(0), A(1), A(2), A(3), A(4), A(5), A(6), A(7), A(8), 0}));
}
static void D8Dev_CreateCubeTexture(KCpu* c) {
    ret(c, 7, d8_call(c, Dev_CreateCubeTexture, {A(0), A(1), A(2), A(3), A(4), A(5), A(6), 0}));
}
static void D8Dev_CreateVertexBuffer(KCpu* c) {
    ret(c, 6, d8_call(c, Dev_CreateVertexBuffer, {A(0), A(1), A(2), A(3), A(4), A(5), 0}));
}
static void D8Dev_CreateIndexBuffer(KCpu* c) {
    ret(c, 6, d8_call(c, Dev_CreateIndexBuffer, {A(0), A(1), A(2), A(3), A(4), A(5), 0}));
}
static void D8Dev_CreateRenderTarget(KCpu* c) {   // (this, w, h, format, multisample, lockable, surface**)
    ret(c, 7, d8_call(c, Dev_CreateRenderTarget, {A(0), A(1), A(2), A(3), A(4), 0, A(5), A(6), 0}));
}
static void D8Dev_CreateDepthStencilSurface(KCpu* c) {   // (this, w, h, format, multisample, surface**)
    ret(c, 6, d8_call(c, Dev_CreateDepthStencilSurface, {A(0), A(1), A(2), A(3), A(4), 0, 0, A(5), 0}));
}
static void D8Dev_CreateImageSurface(KCpu* c) {   // (this, w, h, format, surface**): a system memory surface
    ret(c, 5, d8_call(c, Dev_CreateOffscreenPlainSurface, {A(0), A(1), A(2), A(3), 2 /* D3DPOOL_SYSTEMMEM */, A(4), 0}));
}
// (this, source, source rects, count, destination, destination points): pixels copied between surfaces of one
// format, whole surface to whole surface without rectangles
static void D8Dev_CopyRects(KCpu* c) {
    uint32_t src = A(1), rects = A(2), n = A(3), dst = A(4), pts = A(5);
    Surf* s = H<Surf>(src);
    Surf* t = H<Surf>(dst);
    if (!s || !t) { ret(c, 6, D3DERR_INVALIDCALL); return; }
    uint32_t rc = d8_tmp(), pt = d8_tmp() + 16;
    uint32_t r = 0;
    for (uint32_t k = 0; k < (rects && n ? n : 1u); ++k) {
        if (rects && n) memcpy(KMEM + rc, KMEM + rects + 16 * k, 16);
        else { wr32(rc, 0); wr32(rc + 4, 0); wr32(rc + 8, s->w); wr32(rc + 12, s->h); }
        if (pts && rects && n) memcpy(KMEM + pt, KMEM + pts + 8 * k, 8);
        else { wr32(pt, rd32(rc)); wr32(pt + 4, rd32(rc + 4)); }
        if (s->pool == 2 && t->pool != 2) {
            r = d8_call(c, Dev_UpdateSurface, {A(0), src, rc, dst, pt});
        } else {
            uint32_t drc = d8_tmp() + 32;
            uint32_t w = rd32(rc + 8) - rd32(rc), h = rd32(rc + 12) - rd32(rc + 4);
            wr32(drc, rd32(pt)); wr32(drc + 4, rd32(pt + 4)); wr32(drc + 8, rd32(pt) + w); wr32(drc + 12, rd32(pt + 4) + h);
            r = d8_call(c, Dev_StretchRect, {A(0), src, rc, dst, drc, 0});
        }
    }
    ret(c, 6, r);
}
// (this, render target or null for "keep", depth buffer or null for none)
static void D8Dev_SetRenderTarget(KCpu* c) {
    uint32_t r = 0;
    if (A(1)) r = d8_call(c, Dev_SetRenderTarget, {A(0), 0, A(1)});
    d8_call(c, Dev_SetDepthStencilSurface, {A(0), A(2)});
    ret(c, 3, r);
}
static void D8Dev_GetRenderTarget(KCpu* c) { ret(c, 2, d8_call(c, Dev_GetRenderTarget, {A(0), 0, A(1)})); }
// state blocks are tokens here: the Direct3D 9 state block object's address
static void D8Dev_ApplyStateBlock(KCpu* c) { if (A(1)) d8_call(c, SB_Apply, {A(1)}); ret(c, 2, 0); }
static void D8Dev_CaptureStateBlock(KCpu* c) { if (A(1)) d8_call(c, SB_Capture, {A(1)}); ret(c, 2, 0); }
static void D8Dev_DeleteStateBlock(KCpu* c) { if (A(1)) d8_call(c, SB_Release, {A(1)}); ret(c, 2, 0); }
// Texture stage states 13-21 and 25 are Direct3D 9's sampler states
static int d8_sampler_state(uint32_t tss) {
    switch (tss) {
    case 13: return 1;    // ADDRESSU
    case 14: return 2;    // ADDRESSV
    case 25: return 3;    // ADDRESSW
    case 15: return 4;    // BORDERCOLOR
    case 16: return 5;    // MAGFILTER
    case 17: return 6;    // MINFILTER
    case 18: return 7;    // MIPFILTER
    case 19: return 8;    // MIPMAPLODBIAS
    case 20: return 9;    // MAXMIPLEVEL
    case 21: return 10;   // MAXANISOTROPY
    default: return 0;
    }
}
static void D8Dev_SetTextureStageState(KCpu* c) {
    int s = d8_sampler_state(A(2));
    uint32_t v = A(3);
    // filters: Direct3D 8's flat cubic (4) and Gaussian cubic (5) have no Direct3D 9 number of their own
    if ((s == 5 || s == 6) && v > 3) v = 2;
    if (s) ret(c, 4, d8_call(c, Dev_SetSamplerState, {A(0), A(1), (uint32_t)s, v}));
    else ret(c, 4, d8_call(c, Dev_SetTextureStageState, {A(0), A(1), A(2), A(3)}));
}
static void D8Dev_GetTextureStageState(KCpu* c) {
    int s = d8_sampler_state(A(2));
    if (s) ret(c, 4, d8_call(c, Dev_GetSamplerState, {A(0), A(1), (uint32_t)s, A(3)}));
    else ret(c, 4, d8_call(c, Dev_GetTextureStageState, {A(0), A(1), A(2), A(3)}));
}
// (this, type, min index, vertex count, start index, primitive count): the base vertex comes from SetIndices
static void D8Dev_DrawIndexedPrimitive(KCpu* c) {
    ret(c, 6, d8_call(c, Dev_DrawIndexedPrimitive, {A(0), A(1), g_d8_base_vertex, A(2), A(3), A(4), A(5)}));
}
// A vertex shader handle is an FVF code unless it came from CreateVertexShader (which isn't offered)
static void D8Dev_SetVertexShader(KCpu* c) { ret(c, 2, d8_call(c, Dev_SetFVF, {A(0), A(1)})); }
static void D8Dev_GetVertexShader(KCpu* c) { ret(c, 2, d8_call(c, Dev_GetFVF, {A(0), A(1)})); }
static void D8Dev_SetStreamSource(KCpu* c) { ret(c, 4, d8_call(c, Dev_SetStreamSource, {A(0), A(1), A(2), 0, A(3)})); }
static void D8Dev_GetStreamSource(KCpu* c) { ret(c, 4, d8_call(c, Dev_GetStreamSource, {A(0), A(1), A(2), 0, A(3)})); }
static void D8Dev_SetIndices(KCpu* c) {
    g_d8_base_vertex = A(2);
    ret(c, 3, d8_call(c, Dev_SetIndices, {A(0), A(1)}));
}
static void D8Dev_GetIndices(KCpu* c) {
    if (A(2)) wr32(A(2), g_d8_base_vertex);
    ret(c, 3, d8_call(c, Dev_GetIndices, {A(0), A(1)}));
}

// ---- surfaces and textures: D3DSURFACE_DESC has Size where Direct3D 9 has the multisample type and quality
static void d8_desc(uint32_t p) {
    uint32_t w = rd32(p + 24), h = rd32(p + 28);
    wr32(p + 16, pitch_of(rd32(p), w) * h);
    wr32(p + 20, 0);
}
static void D8Surf_GetDesc(KCpu* c) {
    uint32_t r = d8_call(c, Surf_GetDesc, {A(0), A(1)});
    d8_desc(A(1));
    ret(c, 2, r);
}
static void D8Tex_GetLevelDesc(KCpu* c) {
    Tex* t = H<Tex>(A(0));
    if (t && t->kind == 2) {   // D3DVOLUME_DESC: format, type, usage, pool, size, width, height, depth
        uint32_t l = A(1), p = A(2);
        wr32(p, t->fmt); wr32(p + 4, 8); wr32(p + 8, t->usage); wr32(p + 12, t->pool);
        wr32(p + 16, 0); wr32(p + 20, t->lw(l)); wr32(p + 24, t->lh(l)); wr32(p + 28, std::max(1u, t->d >> l));
        ret(c, 3, 0);
        return;
    }
    uint32_t r = d8_call(c, Tex_GetLevelDesc, {A(0), A(1), A(2)});
    d8_desc(A(2));
    ret(c, 3, r);
}

static void d8_method_tables() {
    c_d3d9.name = "IDirect3D8";
    c_d3d9.methods = iunknown();
    c_d3d9.methods.insert(c_d3d9.methods.end(), {
        {"RegisterSoftwareDevice", 2, nullptr}, {"GetAdapterCount", 1, D3D9_GetAdapterCount},
        {"GetAdapterIdentifier", 4, D8_GetAdapterIdentifier}, {"GetAdapterModeCount", 2, D8_GetAdapterModeCount},
        {"EnumAdapterModes", 4, D8_EnumAdapterModes}, {"GetAdapterDisplayMode", 3, D3D9_GetAdapterDisplayMode},
        {"CheckDeviceType", 6, D3D9_CheckDeviceType}, {"CheckDeviceFormat", 7, D3D9_CheckDeviceFormat},
        {"CheckDeviceMultiSampleType", 6, D8_CheckDeviceMultiSampleType}, {"CheckDepthStencilMatch", 6, D3D9_CheckDepthStencilMatch},
        {"GetDeviceCaps", 4, D8_GetDeviceCaps}, {"GetAdapterMonitor", 2, D3D9_GetAdapterMonitor},
        {"CreateDevice", 7, D8_CreateDevice}});

    c_dev.name = "IDirect3DDevice8";
    c_dev.methods = iunknown();
    c_dev.methods.insert(c_dev.methods.end(), {
        {"TestCooperativeLevel", 1, Dev_TestCooperativeLevel}, {"GetAvailableTextureMem", 1, Dev_GetAvailableTextureMem},
        {"ResourceManagerDiscardBytes", 2, nullptr}, {"GetDirect3D", 2, Dev_GetDirect3D}, {"GetDeviceCaps", 2, D8Dev_GetDeviceCaps},
        {"GetDisplayMode", 2, D8Dev_GetDisplayMode}, {"GetCreationParameters", 2, Dev_GetCreationParameters},
        {"SetCursorProperties", 4, nullptr}, {"SetCursorPosition", 4, nullptr}, {"ShowCursor", 2, nullptr},
        {"CreateAdditionalSwapChain", 3, nullptr, D3DERR_NOTAVAILABLE}, {"Reset", 2, D8Dev_Reset}, {"Present", 5, Dev_Present},
        {"GetBackBuffer", 4, D8Dev_GetBackBuffer}, {"GetRasterStatus", 2, D8Dev_GetRasterStatus},
        {"SetGammaRamp", 3, D8Dev_SetGammaRamp}, {"GetGammaRamp", 2, D8Dev_GetGammaRamp},
        {"CreateTexture", 8, D8Dev_CreateTexture}, {"CreateVolumeTexture", 9, D8Dev_CreateVolumeTexture},
        {"CreateCubeTexture", 7, D8Dev_CreateCubeTexture}, {"CreateVertexBuffer", 6, D8Dev_CreateVertexBuffer},
        {"CreateIndexBuffer", 6, D8Dev_CreateIndexBuffer}, {"CreateRenderTarget", 7, D8Dev_CreateRenderTarget},
        {"CreateDepthStencilSurface", 6, D8Dev_CreateDepthStencilSurface}, {"CreateImageSurface", 5, D8Dev_CreateImageSurface},
        {"CopyRects", 6, D8Dev_CopyRects}, {"UpdateTexture", 3, Dev_UpdateTexture}, {"GetFrontBuffer", 2, nullptr},
        {"SetRenderTarget", 3, D8Dev_SetRenderTarget}, {"GetRenderTarget", 2, D8Dev_GetRenderTarget},
        {"GetDepthStencilSurface", 2, Dev_GetDepthStencilSurface}, {"BeginScene", 1, Dev_BeginScene}, {"EndScene", 1, Dev_EndScene},
        {"Clear", 7, Dev_Clear}, {"SetTransform", 3, Dev_SetTransform}, {"GetTransform", 3, Dev_GetTransform},
        {"MultiplyTransform", 3, Dev_MultiplyTransform}, {"SetViewport", 2, Dev_SetViewport}, {"GetViewport", 2, Dev_GetViewport},
        {"SetMaterial", 2, Dev_SetMaterial}, {"GetMaterial", 2, Dev_GetMaterial}, {"SetLight", 3, Dev_SetLight},
        {"GetLight", 3, Dev_GetLight}, {"LightEnable", 3, Dev_LightEnable}, {"GetLightEnable", 3, Dev_GetLightEnable},
        {"SetClipPlane", 3, nullptr}, {"GetClipPlane", 3, nullptr}, {"SetRenderState", 3, Dev_SetRenderState},
        {"GetRenderState", 3, Dev_GetRenderState}, {"BeginStateBlock", 1, Dev_BeginStateBlock}, {"EndStateBlock", 2, Dev_EndStateBlock},
        {"ApplyStateBlock", 2, D8Dev_ApplyStateBlock}, {"CaptureStateBlock", 2, D8Dev_CaptureStateBlock},
        {"DeleteStateBlock", 2, D8Dev_DeleteStateBlock}, {"CreateStateBlock", 3, Dev_CreateStateBlock},
        {"SetClipStatus", 2, nullptr}, {"GetClipStatus", 2, nullptr}, {"GetTexture", 3, Dev_GetTexture}, {"SetTexture", 3, Dev_SetTexture},
        {"GetTextureStageState", 4, D8Dev_GetTextureStageState}, {"SetTextureStageState", 4, D8Dev_SetTextureStageState},
        {"ValidateDevice", 2, Dev_ValidateDevice}, {"GetInfo", 4, nullptr, 1}, {"SetPaletteEntries", 3, nullptr},
        {"GetPaletteEntries", 3, nullptr}, {"SetCurrentTexturePalette", 2, nullptr}, {"GetCurrentTexturePalette", 2, nullptr},
        {"DrawPrimitive", 4, Dev_DrawPrimitive}, {"DrawIndexedPrimitive", 6, D8Dev_DrawIndexedPrimitive},
        {"DrawPrimitiveUP", 5, Dev_DrawPrimitiveUP}, {"DrawIndexedPrimitiveUP", 9, Dev_DrawIndexedPrimitiveUP},
        {"ProcessVertices", 6, nullptr}, {"CreateVertexShader", 5, nullptr, D3DERR_NOTAVAILABLE},
        {"SetVertexShader", 2, D8Dev_SetVertexShader}, {"GetVertexShader", 2, D8Dev_GetVertexShader},
        {"DeleteVertexShader", 2, nullptr}, {"SetVertexShaderConstant", 4, nullptr}, {"GetVertexShaderConstant", 4, nullptr},
        {"GetVertexShaderDeclaration", 4, nullptr, D3DERR_INVALIDCALL}, {"GetVertexShaderFunction", 4, nullptr, D3DERR_INVALIDCALL},
        {"SetStreamSource", 4, D8Dev_SetStreamSource}, {"GetStreamSource", 4, D8Dev_GetStreamSource},
        {"SetIndices", 3, D8Dev_SetIndices}, {"GetIndices", 3, D8Dev_GetIndices},
        {"CreatePixelShader", 3, nullptr, D3DERR_NOTAVAILABLE}, {"SetPixelShader", 2, nullptr}, {"GetPixelShader", 2, nullptr},
        {"DeletePixelShader", 2, nullptr}, {"SetPixelShaderConstant", 4, nullptr}, {"GetPixelShaderConstant", 4, nullptr},
        {"GetPixelShaderFunction", 4, nullptr, D3DERR_INVALIDCALL}, {"DrawRectPatch", 4, nullptr}, {"DrawTriPatch", 4, nullptr},
        {"DeletePatch", 2, nullptr}});

    // textures: no automatic mipmap methods
    auto basetex8 = [] {
        auto v = resource();
        v.insert(v.end(), {{"SetLOD", 2, nullptr}, {"GetLOD", 1, nullptr}, {"GetLevelCount", 1, Tex_GetLevelCount}});
        return v;
    };
    c_tex.name = "IDirect3DTexture8";
    c_tex.methods = basetex8();
    c_tex.methods.insert(c_tex.methods.end(), {{"GetLevelDesc", 3, D8Tex_GetLevelDesc}, {"GetSurfaceLevel", 3, Tex_GetSurfaceLevel},
                                               {"LockRect", 5, Tex_LockRect}, {"UnlockRect", 2, Tex_UnlockRect}, {"AddDirtyRect", 2, nullptr}});
    c_cube.name = "IDirect3DCubeTexture8";
    c_cube.methods = basetex8();
    c_cube.methods.insert(c_cube.methods.end(), {{"GetLevelDesc", 3, D8Tex_GetLevelDesc}, {"GetCubeMapSurface", 4, Cube_GetCubeMapSurface},
                                                 {"LockRect", 6, Cube_LockRect}, {"UnlockRect", 3, Cube_UnlockRect}, {"AddDirtyRect", 3, nullptr}});
    c_vol.name = "IDirect3DVolumeTexture8";
    c_vol.methods = basetex8();
    c_vol.methods.insert(c_vol.methods.end(), {{"GetLevelDesc", 3, D8Tex_GetLevelDesc}, {"GetVolumeLevel", 3, VolTex_GetVolumeLevel},
                                               {"LockBox", 5, Vol_LockBox}, {"UnlockBox", 2, Vol_UnlockBox}, {"AddDirtyBox", 2, nullptr}});
    // a surface isn't a resource in Direct3D 8: no priority, preload or type, and no GDI device context
    {
        auto r = resource();
        c_surf.name = "IDirect3DSurface8";
        c_surf.methods.assign(r.begin(), r.begin() + 7);
        c_surf.methods.insert(c_surf.methods.end(), {{"GetContainer", 3, Surf_GetContainer}, {"GetDesc", 2, D8Surf_GetDesc},
                                                     {"LockRect", 4, Surf_LockRect}, {"UnlockRect", 1, Surf_UnlockRect}});
    }
    c_vb.name = "IDirect3DVertexBuffer8";
    c_ib.name = "IDirect3DIndexBuffer8";
}

static void Direct3DCreate8(KCpu* c) {   // (sdk version)
    static bool once = false;
    log("Direct3DCreate8(%u)", A(0));
    if (!once) {
        once = true;
        if (c_d3d9.vtbl || c_dev.vtbl || c_tex.vtbl || c_surf.vtbl) { log("Direct3D 8 asked for after Direct3D 9 was used"); ret(c, 1, 0); return; }
        d8_method_tables();
        g_d3d8 = true;
    }
    ret(c, 1, com_new(c_d3d9, nullptr));
}

void register_d3d8() { reg_import("d3d8.dll", "Direct3DCreate8", Direct3DCreate8); }

#undef A
