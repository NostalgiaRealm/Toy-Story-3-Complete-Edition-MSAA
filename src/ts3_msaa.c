/* TS3 MSAA - real multisampling for Toy Story 3: Complete Edition (D3D12).
 *
 * A d3d12.dll that sits next to the game's exe and forwards to the system one.
 * The game renders its 3D scene as: depth prepass -> passes that read that depth
 * (linear depth, shadow mask, SSAO) -> forward colour pass on the same depth ->
 * post-processing. Every target is created with 1 sample. This DLL
 *   - gives the scene depth and scene colour targets a multisampled twin,
 *   - binds the twins, and multisampled variants of the pipelines, in scene passes,
 *   - resolves a twin into the game's own texture right before the game reads it.
 * It also turns on 16x anisotropic filtering, which the game requests but never enables.
 * Shaders, UI, shadow maps and half-resolution effects are left alone.
 */
#define COBJMACROS
#define CINTERFACE
#define INITGUID
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#ifdef DEV
#include "dev.h"
#endif

#define FMT_COLOR DXGI_FORMAT_B8G8R8A8_UNORM     /* scene colour */
#define FMT_DEPTH DXGI_FORMAT_R24G8_TYPELESS     /* depth textures */
#define FMT_DSV   DXGI_FORMAT_D24_UNORM_S8_UINT
#define FMT_LINZ  DXGI_FORMAT_R32_FLOAT          /* linear depth, created right after the scene depth */

static HMODULE g_real;
static char g_dir[MAX_PATH];
static UINT g_samples = 8, g_aniso = 16;
static UINT g_screen_area;
static ID3D12Device *g_dev;
static ID3D12DeviceVtbl od;
static ID3D12GraphicsCommandListVtbl oc;
static SRWLOCK g_lock = SRWLOCK_INIT;
static BOOL g_log_on = TRUE;

static void logf_(const char *f, ...)
{
    static FILE *l; static int lines;
    if (!g_log_on || lines > 2000) return;
    if (!l) { char p[MAX_PATH + 32]; snprintf(p, sizeof p, "%sts3_msaa.log", g_dir); l = fopen(p, "w"); if (!l) { g_log_on = FALSE; return; } }
    va_list a; va_start(a, f); vfprintf(l, f, a); va_end(a); fputc('\n', l); fflush(l); lines++;
}

/* ---------------------------------------------------------------- targets */
typedef struct {
    ID3D12Resource *res;                 /* the game's texture */
    UINT w, h; DXGI_FORMAT fmt;
    BOOL scene_depth;                    /* depth buffer of the 3D scene */
    ID3D12Resource *ms;                  /* multisampled twin (owned by res) */
    D3D12_CPU_DESCRIPTOR_HANDLE view;    /* RTV or DSV of the twin */
    BOOL dirty;                          /* twin holds something res does not */
} Target;
#define MAX_TARGETS 4096
static Target g_t[MAX_TARGETS]; static int g_nt;
static ID3D12DescriptorHeap *g_rtvh, *g_dsvh; static UINT g_nview[2], g_inc[2];
#define MAX_VIEWS 512

static Target *find_target(ID3D12Resource *r)
{
    if (r) for (int i = g_nt - 1; i >= 0; i--) if (g_t[i].res == r) return &g_t[i];
    return NULL;
}

/* game RTV/DSV descriptor -> target */
#define VN 65536
static struct { SIZE_T h; Target *t; } g_v[VN];
static Target *view_get(SIZE_T h)
{
    for (UINT i = (UINT)((h * 0x9E3779B97F4A7C15ull) >> 48), k = 0; k < VN; k++, i = (i + 1) & (VN - 1)) {
        if (g_v[i].h == h) return g_v[i].t;
        if (!g_v[i].h) return NULL;
    }
    return NULL;
}
static void view_set(SIZE_T h, Target *t)
{
    AcquireSRWLockExclusive(&g_lock);
    for (UINT i = (UINT)((h * 0x9E3779B97F4A7C15ull) >> 48), k = 0; k < VN; k++, i = (i + 1) & (VN - 1))
        if (g_v[i].h == h || !g_v[i].h) { g_v[i].t = t; MemoryBarrier(); g_v[i].h = h; break; }
    ReleaseSRWLockExclusive(&g_lock);
}

/* {6C1D1C9E-7E0B-4F5B-9A61-5453334D5341} */
static const GUID GUID_twin = {0x6c1d1c9e,0x7e0b,0x4f5b,{0x9a,0x61,0x54,0x53,0x33,0x4d,0x53,0x41}};

static BOOL make_twin(Target *t)
{
    BOOL depth = t->fmt == FMT_DEPTH; int k = depth;
    if (t->ms) return TRUE;
    if (g_nview[k] >= MAX_VIEWS) return FALSE;
    D3D12_HEAP_PROPERTIES hp = { .Type = D3D12_HEAP_TYPE_DEFAULT, .CreationNodeMask = 1, .VisibleNodeMask = 1 };
    D3D12_RESOURCE_DESC d = { .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = t->w, .Height = t->h,
        .DepthOrArraySize = 1, .MipLevels = 1, .Format = t->fmt, .SampleDesc = { g_samples, 0 },
        .Flags = depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
    D3D12_CLEAR_VALUE cv = { .Format = depth ? FMT_DSV : t->fmt };
    if (depth) cv.DepthStencil.Depth = 1.0f;
    ID3D12Resource *ms = NULL;
    HRESULT hr = od.CreateCommittedResource(g_dev, &hp, D3D12_HEAP_FLAG_NONE, &d,
        depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, &IID_ID3D12Resource, (void **)&ms);
    if (FAILED(hr)) { logf_("twin %ux%u failed: %08lx", t->w, t->h, hr); return FALSE; }
    ID3D12DescriptorHeap *hh = depth ? g_dsvh : g_rtvh;
    D3D12_CPU_DESCRIPTOR_HANDLE h; hh->lpVtbl->GetCPUDescriptorHandleForHeapStart(hh, &h);
    h.ptr += (SIZE_T)g_nview[k]++ * g_inc[k];
    if (depth) {
        D3D12_DEPTH_STENCIL_VIEW_DESC v = { .Format = FMT_DSV, .ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS };
        od.CreateDepthStencilView(g_dev, ms, &v, h);
    } else od.CreateRenderTargetView(g_dev, ms, NULL, h);
    /* hand our reference to the game's texture: the twin dies with it */
    t->res->lpVtbl->SetPrivateDataInterface(t->res, &GUID_twin, (IUnknown *)ms);
    ms->lpVtbl->Release(ms);
    t->view = h; t->ms = ms; t->dirty = FALSE;
    logf_("%ux MSAA twin for scene %s %ux%u", g_samples, depth ? "depth" : "colour", t->w, t->h);
    return TRUE;
}

/* -------------------------------------------------------------- pipelines */
typedef struct Pso {
    ID3D12PipelineState *key, *ss, *ms;  /* key = the pointer the game holds */
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d; void *mem;
    BOOL can_ms, failed;
} Pso;
#define PN 32768
static Pso *g_p[PN];
static UINT phash(void *p) { return (UINT)(((UINT64)(SIZE_T)p * 0x9E3779B97F4A7C15ull) >> 49); }
static Pso *pso_get(ID3D12PipelineState *p)
{
    if (p) for (UINT i = phash(p), k = 0; k < PN && g_p[i]; k++, i = (i + 1) & (PN - 1)) if (g_p[i]->key == p) return g_p[i];
    return NULL;
}
static void pso_put(Pso *p)
{
    AcquireSRWLockExclusive(&g_lock);
    for (UINT i = phash(p->key), k = 0; k < PN; k++, i = (i + 1) & (PN - 1))
        if (!g_p[i] || g_p[i]->key == p->key) { MemoryBarrier(); g_p[i] = p; break; }
    ReleaseSRWLockExclusive(&g_lock);
}
static Pso *pso_copy(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *s)
{
    const D3D12_SHADER_BYTECODE *sb[5] = { &s->VS, &s->PS, &s->DS, &s->HS, &s->GS };
    SIZE_T n = 0; UINT ne = s->InputLayout.NumElements;
    for (int i = 0; i < 5; i++) n += (sb[i]->BytecodeLength + 15) & ~(SIZE_T)15;
    n += ne * sizeof(D3D12_INPUT_ELEMENT_DESC);
    for (UINT i = 0; i < ne; i++) n += strlen(s->InputLayout.pInputElementDescs[i].SemanticName) + 1;
    Pso *p = calloc(1, sizeof *p); if (!p) return NULL;
    char *m = p->mem = malloc(n + 16); if (!m) { free(p); return NULL; }
    p->d = *s;
    D3D12_SHADER_BYTECODE *db[5] = { &p->d.VS, &p->d.PS, &p->d.DS, &p->d.HS, &p->d.GS };
    for (int i = 0; i < 5; i++) if (sb[i]->BytecodeLength) {
        memcpy(m, sb[i]->pShaderBytecode, sb[i]->BytecodeLength); db[i]->pShaderBytecode = m; m += (sb[i]->BytecodeLength + 15) & ~(SIZE_T)15; }
    if (ne) {
        D3D12_INPUT_ELEMENT_DESC *e = (void *)m; m += ne * sizeof *e;
        memcpy(e, s->InputLayout.pInputElementDescs, ne * sizeof *e);
        for (UINT i = 0; i < ne; i++) { strcpy(m, e[i].SemanticName); e[i].SemanticName = m; m += strlen(m) + 1; }
        p->d.InputLayout.pInputElementDescs = e;
    }
    if (p->d.pRootSignature) p->d.pRootSignature->lpVtbl->AddRef(p->d.pRootSignature);
    p->d.CachedPSO.pCachedBlob = NULL; p->d.CachedPSO.CachedBlobSizeInBytes = 0;
    return p;
}
static ID3D12PipelineState *pso_variant(Pso *p, BOOL ms)
{
    ID3D12PipelineState **slot = ms ? &p->ms : &p->ss;
    if (*slot) return *slot;
    if (p->failed || (ms && !p->can_ms)) return p->key;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = p->d;
    if (ms) { d.SampleDesc.Count = g_samples; d.RasterizerState.MultisampleEnable = TRUE; }
    HRESULT hr = od.CreateGraphicsPipelineState(g_dev, &d, &IID_ID3D12PipelineState, (void **)slot);
    if (FAILED(hr)) { logf_("pipeline variant (ms=%d) failed: %08lx", ms, hr); p->failed = TRUE; *slot = NULL; return p->key; }
    return *slot;
}

/* ---------------------------------------------------- command list state */
typedef struct {
    ID3D12GraphicsCommandList *c;
    ID3D12GraphicsCommandList1 *c1;
    UINT n; BOOL single, has_z;
    D3D12_CPU_DESCRIPTOR_HANDLE rt[8], z;
    Target *ct, *zt;                     /* colour / depth target currently set */
    BOOL ms;                             /* twins are bound */
    ID3D12PipelineState *want, *bound; Pso *pso;
} List;
static List g_l[64]; static int g_nl;
static List *g_cur;                      /* list the renderer touched last */
static List *list_get(ID3D12GraphicsCommandList *c)
{
    if (g_cur && g_cur->c == c) return g_cur;
    for (int i = 0; i < g_nl; i++) if (g_l[i].c == c) return &g_l[i];
    return NULL;
}

static void barrier2(List *l, Target *t, D3D12_RESOURCE_STATES ss0, D3D12_RESOURCE_STATES ss1, D3D12_RESOURCE_STATES ms0, D3D12_RESOURCE_STATES ms1)
{
    D3D12_RESOURCE_BARRIER b[2]; memset(b, 0, sizeof b);
    b[0].Type = b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[0].Transition.Subresource = b[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[0].Transition.pResource = t->res; b[0].Transition.StateBefore = ss0; b[0].Transition.StateAfter = ss1;
    b[1].Transition.pResource = t->ms;  b[1].Transition.StateBefore = ms0; b[1].Transition.StateAfter = ms1;
    oc.ResourceBarrier(l->c, 2, b);
}
/* twin -> game texture; the texture is in `state` before and after */
static void resolve(List *l, Target *t, D3D12_RESOURCE_STATES state)
{
    if (!t->ms || !t->dirty) return;
    BOOL depth = t->fmt == FMT_DEPTH;
    D3D12_RESOURCE_STATES w = depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier2(l, t, state, D3D12_RESOURCE_STATE_RESOLVE_DEST, w, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    if (depth) /* nearest sample: silhouettes keep the depth of the object in front */
        l->c1->lpVtbl->ResolveSubresourceRegion(l->c1, t->res, 0, 0, 0, t->ms, 0, NULL, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, D3D12_RESOLVE_MODE_MIN);
    else
        oc.ResolveSubresource(l->c, t->res, 0, t->ms, 0, t->fmt);
    barrier2(l, t, D3D12_RESOURCE_STATE_RESOLVE_DEST, state, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, w);
    t->dirty = FALSE;
}

/* bind what this pass should render to: the twins, or the game's own targets */
static void bind_targets(List *l)
{
    BOOL ms = FALSE;
    if (l->n == 0) ms = l->zt && l->zt->ms;
    else if (l->n == 1 && l->ct && l->ct->ms) {
        ms = !l->has_z || (l->zt && l->zt->ms);
        if (!ms) { static int once; if (!once++) logf_("scene colour used with a foreign depth buffer"); }
    }
    l->ms = ms;
    if (!ms) { oc.OMSetRenderTargets(l->c, l->n, l->n ? l->rt : NULL, l->single, l->has_z ? &l->z : NULL); return; }
    oc.OMSetRenderTargets(l->c, l->n, l->n ? &l->ct->view : NULL, FALSE, l->has_z ? &l->zt->view : NULL);
}

static void before_draw(List *l)
{
    Pso *p = l->pso;
    /* A colour target that is depth-tested against the scene depth is scene colour. */
    if (!l->ms && l->n == 1 && p && p->can_ms && l->zt && l->zt->ms && l->ct && !l->ct->ms && l->ct->fmt == FMT_COLOR
        && p->d.DepthStencilState.DepthEnable && l->ct->w == l->zt->w && l->ct->h == l->zt->h && make_twin(l->ct)) {
        static const FLOAT zero[4];
        oc.ClearRenderTargetView(l->c, l->ct->view, zero, 0, NULL);
        bind_targets(l);
    }
    ID3D12PipelineState *w = p ? pso_variant(p, l->ms) : l->want;
    if (w && w != l->bound) { oc.SetPipelineState(l->c, w); l->bound = w; }
    if (l->ms) { if (l->n) l->ct->dirty = TRUE; if (l->has_z && (!p || p->d.DepthStencilState.DepthWriteMask)) l->zt->dirty = TRUE; }
}

/* ---------------------------------------------------- command list hooks */
static void STDMETHODCALLTYPE cOM(ID3D12GraphicsCommandList *c, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE *h, BOOL s, const D3D12_CPU_DESCRIPTOR_HANDLE *z)
{
    List *l = list_get(c);
    if (!l || n > 8) { oc.OMSetRenderTargets(c, n, h, s, z); return; }
    g_cur = l; l->n = n; l->single = s; l->has_z = z != NULL;
    for (UINT i = 0; i < (s && n ? 1 : n); i++) l->rt[i] = h[i];
    if (z) l->z = *z;
    l->ct = n == 1 ? view_get(h[0].ptr) : NULL;
    l->zt = z ? view_get(z->ptr) : NULL;
    if (l->zt && l->zt->scene_depth && !l->zt->ms && !make_twin(l->zt)) l->zt->scene_depth = FALSE;
    bind_targets(l);
}
static void STDMETHODCALLTYPE cPS(ID3D12GraphicsCommandList *c, ID3D12PipelineState *p)
{
    List *l = list_get(c);
    if (!l) { oc.SetPipelineState(c, p); return; }
    l->want = p; l->pso = pso_get(p);
    if (!l->pso) { oc.SetPipelineState(c, p); l->bound = p; }     /* compute or untracked */
}
static void STDMETHODCALLTYPE cDI(ID3D12GraphicsCommandList *c, UINT a, UINT b, UINT d, INT e, UINT f)
{ List *l = list_get(c); if (l) before_draw(l); oc.DrawIndexedInstanced(c, a, b, d, e, f); }
static void STDMETHODCALLTYPE cD(ID3D12GraphicsCommandList *c, UINT a, UINT b, UINT d, UINT e)
{ List *l = list_get(c); if (l) before_draw(l); oc.DrawInstanced(c, a, b, d, e); }
static void STDMETHODCALLTYPE cEI(ID3D12GraphicsCommandList *c, ID3D12CommandSignature *s, UINT n, ID3D12Resource *a, UINT64 ao, ID3D12Resource *b, UINT64 bo)
{ List *l = list_get(c); if (l && l->pso) before_draw(l); oc.ExecuteIndirect(c, s, n, a, ao, b, bo); }
static void STDMETHODCALLTYPE cCR(ID3D12GraphicsCommandList *c, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT *v, UINT n, const D3D12_RECT *r)
{
    Target *t = view_get(h.ptr);
    if (t && t->ms) { oc.ClearRenderTargetView(c, t->view, v, n, r); t->dirty = TRUE; }
    else oc.ClearRenderTargetView(c, h, v, n, r);
}
static void STDMETHODCALLTYPE cCD(ID3D12GraphicsCommandList *c, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT d, UINT8 s, UINT n, const D3D12_RECT *r)
{
    Target *t = view_get(h.ptr);
    if (t && t->ms) { oc.ClearDepthStencilView(c, t->view, f, d, s, n, r); t->dirty = TRUE; }
    oc.ClearDepthStencilView(c, h, f, d, s, n, r);
}
static void STDMETHODCALLTYPE cRB(ID3D12GraphicsCommandList *c, UINT n, const D3D12_RESOURCE_BARRIER *b)
{
    List *l = list_get(c);
    if (l) for (UINT i = 0; i < n; i++) if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION
        && (b[i].Transition.StateBefore & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE))) {
        Target *t = find_target(b[i].Transition.pResource);
        if (t && t->ms && t->dirty) resolve(l, t, b[i].Transition.StateBefore);
    }
    oc.ResourceBarrier(c, n, b);
}
static HRESULT STDMETHODCALLTYPE cReset(ID3D12GraphicsCommandList *c, ID3D12CommandAllocator *a, ID3D12PipelineState *p)
{
    List *l = list_get(c);
    if (l) { l->n = 0; l->has_z = l->ms = FALSE; l->ct = l->zt = NULL; l->want = l->bound = p; l->pso = pso_get(p); }
    return oc.Reset(c, a, p);
}
static void STDMETHODCALLTYPE cClear(ID3D12GraphicsCommandList *c, ID3D12PipelineState *p)
{
    List *l = list_get(c);
    if (l) { l->n = 0; l->has_z = l->ms = FALSE; l->ct = l->zt = NULL; l->want = l->bound = p; l->pso = pso_get(p); }
    oc.ClearState(c, p);
}

static void hook(void *slot, void *fn)
{
    DWORD o; void **s = slot;
    if (*s == fn) return;
    VirtualProtect(s, sizeof *s, PAGE_READWRITE, &o); *s = fn; VirtualProtect(s, sizeof *s, o, &o);
}

/* ----------------------------------------------------------- device hooks */
static HRESULT STDMETHODCALLTYPE dCL(ID3D12Device *d, UINT m, D3D12_COMMAND_LIST_TYPE ty, ID3D12CommandAllocator *a, ID3D12PipelineState *p, REFIID i, void **o)
{
    HRESULT hr = od.CreateCommandList(d, m, ty, a, p, i, o);
    if (SUCCEEDED(hr) && o && *o && ty == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        ID3D12GraphicsCommandList *c = *o; ID3D12GraphicsCommandListVtbl *v = c->lpVtbl;
        ID3D12GraphicsCommandList1 *c1 = NULL;
        static ID3D12GraphicsCommandListVtbl *seen;
        c->lpVtbl->QueryInterface(c, &IID_ID3D12GraphicsCommandList1, (void **)&c1);
        if (!c1) { logf_("no ID3D12GraphicsCommandList1"); return hr; }
        c1->lpVtbl->Release(c1);
        AcquireSRWLockExclusive(&g_lock);
        if (!seen) {
            seen = v; oc = *v;
            hook(&v->OMSetRenderTargets, cOM); hook(&v->SetPipelineState, cPS); hook(&v->DrawIndexedInstanced, cDI);
            hook(&v->DrawInstanced, cD); hook(&v->ExecuteIndirect, cEI); hook(&v->ClearRenderTargetView, cCR);
            hook(&v->ClearDepthStencilView, cCD); hook(&v->ResourceBarrier, cRB); hook(&v->Reset, cReset); hook(&v->ClearState, cClear);
        }
        if (seen == v) {
            List *l = NULL;
            for (int k = 0; k < g_nl; k++) if (g_l[k].c == c) l = &g_l[k];
            if (!l && g_nl < 64) l = &g_l[g_nl++];
            if (l) { memset(l, 0, sizeof *l); l->c1 = c1; l->want = l->bound = p; l->pso = pso_get(p); l->c = c; }
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE dCR(ID3D12Device *d, const D3D12_HEAP_PROPERTIES *hp, D3D12_HEAP_FLAGS hf, const D3D12_RESOURCE_DESC *r,
    D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE *cv, REFIID i, void **o)
{
    HRESULT hr = od.CreateCommittedResource(d, hp, hf, r, s, cv, i, o);
    if (FAILED(hr) || !o || !*o || r->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return hr;
    static Target *last_depth;
    AcquireSRWLockExclusive(&g_lock);
    Target *t = find_target(*o);                       /* address reused by a new texture */
    if (r->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
        if (!t && g_nt < MAX_TARGETS) t = &g_t[g_nt++];
        if (t) {
            Target x = { .res = *o, .w = (UINT)r->Width, .h = r->Height, .fmt = r->Format }; *t = x;
            if (r->DepthOrArraySize != 1 || r->MipLevels != 1 || r->SampleDesc.Count != 1) t->fmt = 0;
            if (t->fmt == FMT_DEPTH) last_depth = t;
            else {
                /* scene depth = depth texture followed by its linear-depth twin; the
                 * half-resolution pair has a quarter of the area and stays as it is */
                if (t->fmt == FMT_LINZ && last_depth && last_depth->w == t->w && last_depth->h == t->h
                    && t->w * t->h * 2 >= g_screen_area && g_screen_area) {
                    last_depth->scene_depth = TRUE; logf_("scene depth buffer %ux%u", t->w, t->h);
                }
                last_depth = NULL;
            }
        }
    } else if (t) t->res = NULL;
    ReleaseSRWLockExclusive(&g_lock);
    return hr;
}
static HRESULT STDMETHODCALLTYPE dGP(ID3D12Device *d, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *g, REFIID i, void **o)
{
    BOOL can = g->SampleDesc.Count == 1 && !g->StreamOutput.NumEntries && !g->Flags
        && (g->DSVFormat == FMT_DSV || g->DSVFormat == DXGI_FORMAT_UNKNOWN)
        && (g->NumRenderTargets == 0 || (g->NumRenderTargets == 1 && g->RTVFormats[0] == FMT_COLOR));
#ifdef DEV
    if (g->DepthStencilState.StencilEnable) logf_("stencil pipeline: rts %u fmt %u z %d", g->NumRenderTargets, g->RTVFormats[0], g->DepthStencilState.DepthEnable);
#endif
    Pso *p = can && o ? pso_copy(g) : NULL;
    if (!p) return od.CreateGraphicsPipelineState(d, g, i, o);
    /* The game builds a pipeline right before its first draw: build the variant that
     * draw needs now, the other one only if it is ever used. */
    BOOL ms = g_cur && g_cur->ms;
    p->can_ms = TRUE;
    ID3D12PipelineState *x = pso_variant(p, ms);
    if (!x) { p->failed = FALSE; ms = FALSE; HRESULT hr = od.CreateGraphicsPipelineState(d, g, i, o); if (FAILED(hr)) return hr; p->ss = x = *o; p->can_ms = FALSE; }
    p->key = x; x->lpVtbl->AddRef(x); *o = x;          /* one reference stays with the table */
    pso_put(p);
    return S_OK;
}
static void STDMETHODCALLTYPE dRTV(ID3D12Device *d, ID3D12Resource *r, const D3D12_RENDER_TARGET_VIEW_DESC *v, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    Target *t = find_target(r); od.CreateRenderTargetView(d, r, v, h);
    view_set(h.ptr, t);
    if (r && !t) {                   /* swapchain buffer */
        D3D12_RESOURCE_DESC q; r->lpVtbl->GetDesc(r, &q);
        if (g_screen_area != (UINT)q.Width * q.Height) logf_("output %ux%u", (UINT)q.Width, q.Height);
        g_screen_area = (UINT)q.Width * q.Height;
    }
}
static void STDMETHODCALLTYPE dDSV(ID3D12Device *d, ID3D12Resource *r, const D3D12_DEPTH_STENCIL_VIEW_DESC *v, D3D12_CPU_DESCRIPTOR_HANDLE h)
{ od.CreateDepthStencilView(d, r, v, h); view_set(h.ptr, find_target(r)); }
static void STDMETHODCALLTYPE dCpS(ID3D12Device *d, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE a, D3D12_CPU_DESCRIPTOR_HANDLE b, D3D12_DESCRIPTOR_HEAP_TYPE t)
{
    if (t >= D3D12_DESCRIPTOR_HEAP_TYPE_RTV) { UINT inc = g_inc[t - 2]; for (UINT i = 0; i < n; i++) view_set(a.ptr + i * inc, view_get(b.ptr + i * inc)); }
    od.CopyDescriptorsSimple(d, n, a, b, t);
}
static void STDMETHODCALLTYPE dCp(ID3D12Device *d, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE *a, const UINT *an, UINT ns, const D3D12_CPU_DESCRIPTOR_HANDLE *b, const UINT *bn, D3D12_DESCRIPTOR_HEAP_TYPE t)
{
    if (t >= D3D12_DESCRIPTOR_HEAP_TYPE_RTV) {
        UINT inc = g_inc[t - 2], si = 0, so = 0;
        for (UINT i = 0; i < nd; i++) for (UINT k = 0; k < (an ? an[i] : 1); k++) {
            while (si < ns && so >= (bn ? bn[si] : 1)) { si++; so = 0; }
            if (si >= ns) break;
            view_set(a[i].ptr + k * inc, view_get(b[si].ptr + so++ * inc));
        }
    }
    od.CopyDescriptors(d, nd, a, an, ns, b, bn, t);
}

/* --------------------------------------------------------------- samplers */
#ifdef DEV
static void log_sampler(const char *w, UINT f, UINT u, UINT v, FLOAT bias, UINT an, UINT cmp, FLOAT lo, FLOAT hi)
{
    static struct { UINT k[5]; FLOAT b, lo, hi; } seen[256]; static int n;
    for (int i = 0; i < n; i++) if (seen[i].k[0] == f && seen[i].k[1] == u && seen[i].k[2] == v && seen[i].k[3] == an && seen[i].b == bias && seen[i].hi == hi && seen[i].lo == lo) return;
    if (n < 256) { seen[n].k[0] = f; seen[n].k[1] = u; seen[n].k[2] = v; seen[n].k[3] = an; seen[n].b = bias; seen[n].lo = lo; seen[n].hi = hi; n++; }
    logf_("%s sampler filter 0x%x address %u/%u bias %.2f aniso %u cmp %u lod %.1f..%.1f", w, f, u, v, bias, an, cmp, lo, hi);
}
#endif
static void STDMETHODCALLTYPE dSmp(ID3D12Device *d, const D3D12_SAMPLER_DESC *s, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
#ifdef DEV
    log_sampler("heap", s->Filter, s->AddressU, s->AddressV, s->MipLODBias, s->MaxAnisotropy, s->ComparisonFunc, s->MinLOD, s->MaxLOD);
#endif
    /* The game asks for 2x-5x anisotropy on materials but creates every sampler as
     * plain trilinear, which ignores it. World textures wrap or carry such a request;
     * clamped samplers without one belong to post-processing and shadows. */
    D3D12_SAMPLER_DESC x = *s;
    if (g_aniso > 1 && s->Filter == D3D12_FILTER_MIN_MAG_MIP_LINEAR
        && (s->MaxAnisotropy > 1 || s->AddressU != D3D12_TEXTURE_ADDRESS_MODE_CLAMP || s->AddressV != D3D12_TEXTURE_ADDRESS_MODE_CLAMP)) {
        static int once; if (!once++) logf_("anisotropic filtering: %ux", g_aniso);
        x.Filter = D3D12_FILTER_ANISOTROPIC; x.MaxAnisotropy = g_aniso;
    }
    od.CreateSampler(d, &x, h);
}

/* ---------------------------------------------------------------- set up */
static BOOL msaa_supported(ID3D12Device *d)
{
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q = { .Format = FMT_COLOR, .SampleCount = g_samples };
    if (FAILED(od.CheckFeatureSupport(d, D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof q)) || !q.NumQualityLevels) return FALSE;
    q.Format = FMT_DSV; q.SampleCount = g_samples; q.NumQualityLevels = 0;
    return SUCCEEDED(od.CheckFeatureSupport(d, D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof q)) && q.NumQualityLevels;
}
static void attach(ID3D12Device *d)
{
    ID3D12DeviceVtbl *v = d->lpVtbl;
    if ((void *)v->CreateCommandList == (void *)dCL) return;
    if ((void *)v->CreateSampler == (void *)dSmp) return;
    od = *v; g_dev = d;
    hook(&v->CreateSampler, dSmp);
    while (g_samples > 1 && !msaa_supported(d)) g_samples /= 2;
    if (g_samples < 2) { logf_("MSAA off"); return; }
    for (int k = 0; k < 2; k++) {
        D3D12_DESCRIPTOR_HEAP_DESC h = { .Type = k ? D3D12_DESCRIPTOR_HEAP_TYPE_DSV : D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = MAX_VIEWS };
        if (FAILED(od.CreateDescriptorHeap(d, &h, &IID_ID3D12DescriptorHeap, (void **)(k ? &g_dsvh : &g_rtvh)))) { logf_("no descriptor heap"); return; }
        g_inc[k] = od.GetDescriptorHandleIncrementSize(d, h.Type);
    }
    hook(&v->CreateCommandList, dCL); hook(&v->CreateCommittedResource, dCR); hook(&v->CreateGraphicsPipelineState, dGP);
    hook(&v->CreateRenderTargetView, dRTV); hook(&v->CreateDepthStencilView, dDSV);
    hook(&v->CopyDescriptorsSimple, dCpS); hook(&v->CopyDescriptors, dCp);
    logf_("TS3 MSAA active: %ux", g_samples);
}

typedef HRESULT (WINAPI *CreateFn)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
typedef HRESULT (WINAPI *SerFn)(const void *, int, void **, void **);
HRESULT WINAPI ts3_CreateDevice(IUnknown *a, D3D_FEATURE_LEVEL l, REFIID i, void **o)
{
    CreateFn f = (CreateFn)GetProcAddress(g_real, "D3D12CreateDevice");
    if (!f) return E_FAIL;
    HRESULT hr = f(a, l, i, o);
    if (SUCCEEDED(hr) && o && *o && (g_samples > 1 || g_aniso > 1)) attach(*o);
    return hr;
}
HRESULT WINAPI ts3_Serialize(const void *a, int b, void **c, void **e)
{
    SerFn f = (SerFn)GetProcAddress(g_real, "D3D12SerializeRootSignature");
#ifdef DEV
    const D3D12_ROOT_SIGNATURE_DESC *q = a;
    for (UINT i = 0; i < q->NumStaticSamplers; i++) { const D3D12_STATIC_SAMPLER_DESC *s = &q->pStaticSamplers[i];
        log_sampler("static", s->Filter, s->AddressU, s->AddressV, s->MipLODBias, s->MaxAnisotropy, s->ComparisonFunc, s->MinLOD, s->MaxLOD); }
#endif
    return f ? f(a, b, c, e) : E_FAIL;
}
BOOL WINAPI DllMain(HINSTANCE inst, DWORD why, void *p)
{
    if (why == DLL_PROCESS_ATTACH) {
        char s[MAX_PATH + 32]; DisableThreadLibraryCalls(inst);
        GetModuleFileNameA(inst, g_dir, MAX_PATH - 1); char *e = strrchr(g_dir, '\\'); if (e) e[1] = 0;
        snprintf(s, sizeof s, "%sts3_msaa.ini", g_dir);
        g_samples = GetPrivateProfileIntA("msaa", "samples", 8, s);
        if (g_samples != 2 && g_samples != 4 && g_samples != 8) g_samples = 1;
        g_aniso = GetPrivateProfileIntA("textures", "anisotropy", 16, s);
        if (g_aniso > 16) g_aniso = 16;
        GetSystemDirectoryA(s, MAX_PATH); strcat(s, "\\d3d12.dll");
        g_real = LoadLibraryA(s);
#ifdef DEV
        dev_init();
#endif
        if (!g_real) return FALSE;
    }
    return TRUE;
}
