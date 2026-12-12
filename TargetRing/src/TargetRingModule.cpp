#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <d3d8.h>

#include "SceneHook.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

using lua_State = struct lua_State;
using lua_CFunction = int(__cdecl*)(lua_State*);

using fn_createtable = void(__cdecl*)(lua_State*, int, int);
using fn_pushcclosure = void(__cdecl*)(lua_State*, lua_CFunction, int);
using fn_setfield = void(__cdecl*)(lua_State*, int, char const*);
using fn_pushvalue = void(__cdecl*)(lua_State*, int);
using fn_pushstring = void(__cdecl*)(lua_State*, char const*);
using fn_gettop = int(__cdecl*)(lua_State*);
using fn_tonumber = double(__cdecl*)(lua_State*, int);

constexpr int kGlobalsIndex = -10002;

struct LuaApi {
    fn_createtable createtable = nullptr;
    fn_pushcclosure pushcclosure = nullptr;
    fn_setfield setfield = nullptr;
    fn_pushvalue pushvalue = nullptr;
    fn_pushstring pushstring = nullptr;
    fn_gettop gettop = nullptr;
    fn_tonumber tonumber = nullptr;

    bool ready() const {
        return createtable && pushcclosure && setfield && pushvalue
            && pushstring && gettop && tonumber;
    }
};

LuaApi g_lua {};

struct Position {
    float east = 0.0f;
    float north = 0.0f;
    float height = 0.0f;
};

struct DrawVertex {
    float x;
    float y;
    float z;
    float rhw;
    DWORD color;
};

struct MotionState {
    Position pos {};
    Position velocity {};
    DWORD last_ms = 0;
    bool initialized = false;
};

struct Ring {
    DWORD index = 0;
    float heading = 0.0f;
    bool has_heading = false;
    Position centre;
    float radius = 0.0f;
    DWORD color = 0;
    bool active = false;
};

constexpr int kMaxRings = 64;
constexpr int ring_slices_ = 48;
constexpr int max_batch_vertices_ = 8192;
constexpr float kGroundClearance = 0.05f;
constexpr float kTwoPi = 6.28318530718f;
constexpr std::uintptr_t kDisplayHeading = 0x048;

// Ring geometry is a fraction of the entity's footprint radius so it scales from
// a hare to a dragon without retuning. Thick bright ring outside, thin ring
// inside, and a wide low-alpha glow pass underneath at the same radius.
constexpr float kMainBand = 0.075f;
constexpr float kGlowBand = 0.900f;
constexpr float kGlowAlpha = 0.200f;
constexpr float kRearFade = 0.120f;
constexpr float kFadeCurve = 0.500f;
constexpr float kRuneSize = 0.120f;
constexpr float kPulseDepth = 0.200f;
constexpr unsigned kPulsePeriodMs = 800;
constexpr float kInnerScale = 0.680f;
constexpr float kInnerBand = 0.030f;
constexpr float kArrowTip = 0.960f;
constexpr float kArrowBase = 0.520f;
constexpr float kArrowHalf = 0.300f;
constexpr float kArrowNotch = 0.720f;
constexpr float kSmoothBlend = 0.72f;
constexpr DWORD kMaxIndex = 0x900;
// entity+0x004 is the client's *predicted* position and leads the mesh while a
// mob runs. The display object's nameplate base is where the model is actually
// drawn, so that is preferred and 0x004 is only a fallback for unrendered
// entities. Layout per Windower's libraries/memory/types.lua.
constexpr std::uintptr_t kEntityDisplayPos = 0x004;
constexpr std::uintptr_t kEntityDisplayPtr = 0x0A0;
constexpr std::uintptr_t kDisplayNameplateBase = 0x678;
constexpr std::uintptr_t kDisplayPosition = 0x034;
constexpr std::uintptr_t kEntityTargetType = 0x0EE;
// target_type 3 covers doors, lamps and similar fixed-model objects. Their
// entity record frequently sits at a staging position well away from where the
// mesh is drawn, so the display object's own position is used instead.
constexpr unsigned char kTargetTypeObject = 3;

// 0 = use the display position, 1 = skip objects entirely, 2 = old behaviour.
int g_object_mode = 0;
Ring g_rings[kMaxRings] {};
SRWLOCK g_ring_lock = SRWLOCK_INIT;
unsigned long g_ring_gen = 0;

struct Kept {
    DWORD index = 0;
    unsigned long gen = 0;
    float heading = 0.0f;
    bool has_heading = false;
};

Kept g_kept[kMaxRings] {};
MotionState g_motion[kMaxIndex] {};
volatile bool g_samples_fresh = false;
volatile int g_ring_count = 0;

// The scene hook owns the draw_scene patch; this module only registers a
// callback with it. See ../SceneHook/SceneHook.md.
SceneBus* g_bus = nullptr;
int g_bus_slot = -1;
std::uintptr_t g_renderer = 0;
std::uintptr_t g_device = 0;
std::uintptr_t g_last_renderer = 0;
constexpr std::size_t kRendererScanWindow = 0x8000;
constexpr std::size_t kDeviceVtableEntries = 90;
constexpr unsigned long kDeviceRetryFrames = 30;
constexpr unsigned long kMaxDeviceAttempts = 240;
unsigned long g_device_frames = 0;
unsigned long g_device_attempts = 0;
char g_status[192] = "idle";

bool page_readable(DWORD protect) {
    if (protect & (PAGE_GUARD | PAGE_NOACCESS)) {
        return false;
    }

    switch (protect & 0xFF) {
    case PAGE_READONLY:
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

bool page_executable(DWORD protect) {
    if (protect & (PAGE_GUARD | PAGE_NOACCESS)) {
        return false;
    }

    switch (protect & 0xFF) {
    case PAGE_EXECUTE:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

bool span_readable(std::uintptr_t address, std::size_t size) {
    if (address == 0 || size == 0) {
        return false;
    }

    MEMORY_BASIC_INFORMATION region {};
    if (!VirtualQuery(reinterpret_cast<void const*>(address), &region, sizeof(region))) {
        return false;
    }

    if (region.State != MEM_COMMIT || !page_readable(region.Protect)) {
        return false;
    }

    std::uintptr_t const low = reinterpret_cast<std::uintptr_t>(region.BaseAddress);
    return address >= low && address + size <= low + region.RegionSize;
}

bool module_range_from_handle(HMODULE module, std::uintptr_t& base, std::size_t& size) {
    base = 0;
    size = 0;

    if (!module) {
        return false;
    }

    base = reinterpret_cast<std::uintptr_t>(module);
    if (!span_readable(base, sizeof(IMAGE_DOS_HEADER))) {
        return false;
    }

    auto const* dos = reinterpret_cast<IMAGE_DOS_HEADER const*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return false;
    }

    std::uintptr_t const nt_address = base + static_cast<std::uintptr_t>(dos->e_lfanew);
    if (!span_readable(nt_address, sizeof(IMAGE_NT_HEADERS32))) {
        return false;
    }

    auto const* nt = reinterpret_cast<IMAGE_NT_HEADERS32 const*>(nt_address);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }

    size = nt->OptionalHeader.SizeOfImage;
    return size != 0;
}

bool module_range(char const* name, std::uintptr_t& base, std::size_t& size) {
    return module_range_from_handle(GetModuleHandleA(name), base, size);
}

std::uintptr_t scan_module(char const* name, unsigned char const* pattern,
    char const* mask, std::size_t length) {
    std::uintptr_t base = 0;
    std::size_t image = 0;
    if (!module_range(name, base, image)) {
        return 0;
    }

    auto const* dos = reinterpret_cast<IMAGE_DOS_HEADER const*>(base);
    auto const* nt = reinterpret_cast<IMAGE_NT_HEADERS32 const*>(
        base + static_cast<std::uintptr_t>(dos->e_lfanew));

    auto const* section = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        if ((section->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) {
            continue;
        }

        std::uintptr_t const start = base + section->VirtualAddress;
        std::size_t const span = section->Misc.VirtualSize;
        if (span <= length || !span_readable(start, span)) {
            continue;
        }

        auto const* bytes = reinterpret_cast<unsigned char const*>(start);
        for (std::size_t offset = 0; offset + length <= span; ++offset) {
            bool hit = true;
            for (std::size_t j = 0; j < length; ++j) {
                if (mask[j] != '?' && bytes[offset + j] != pattern[j]) {
                    hit = false;
                    break;
                }
            }

            if (hit) {
                return start + offset;
            }
        }
    }

    return 0;
}

void* vtable_slot(std::uintptr_t object, int index) {
    if (!span_readable(object, sizeof(std::uintptr_t))) {
        return nullptr;
    }

    std::uintptr_t vtable = 0;
    std::memcpy(&vtable, reinterpret_cast<void const*>(object), sizeof(vtable));

    std::uintptr_t const entry = vtable + static_cast<std::uintptr_t>(index) * sizeof(std::uintptr_t);
    if (!span_readable(entry, sizeof(std::uintptr_t))) {
        return nullptr;
    }

    std::uintptr_t address = 0;
    std::memcpy(&address, reinterpret_cast<void const*>(entry), sizeof(address));
    return reinterpret_cast<void*>(address);
}

bool code_at(void const* address) {
    if (!address) {
        return false;
    }

    MEMORY_BASIC_INFORMATION region {};
    return VirtualQuery(address, &region, sizeof(region))
        && region.State == MEM_COMMIT
        && page_executable(region.Protect);
}

void* com_slot(std::uintptr_t object, int index) {
    void* const fn = vtable_slot(object, index);
    return code_at(fn) ? fn : nullptr;
}

bool com_shaped(std::uintptr_t object) {
    return com_slot(object, 0) && com_slot(object, 1) && com_slot(object, 2);
}

using fn_get_device = long(__stdcall*)(void*, void**);
using fn_release = unsigned long(__stdcall*)(void*);
using fn_get_transform = long(__stdcall*)(void*, DWORD, D3DMATRIX*);
using fn_get_viewport = long(__stdcall*)(void*, D3DVIEWPORT8*);
using fn_get_render_state = long(__stdcall*)(void*, DWORD, DWORD*);
using fn_set_render_state = long(__stdcall*)(void*, DWORD, DWORD);
using fn_get_vertex_shader = long(__stdcall*)(void*, DWORD*);
using fn_set_vertex_shader = long(__stdcall*)(void*, DWORD);
using fn_get_texture = long(__stdcall*)(void*, DWORD, void**);
using fn_set_texture = long(__stdcall*)(void*, DWORD, void*);
using fn_draw_up = long(__stdcall*)(void*, DWORD, unsigned, void const*, unsigned);

void* d3d_device_ = nullptr;

long dev_GetTransform(DWORD state, D3DMATRIX* out) {
    auto f = reinterpret_cast<fn_get_transform>(vtable_slot(g_device, 38));
    return f ? f(d3d_device_, state, out) : -1;
}

long dev_GetViewport(D3DVIEWPORT8* out) {
    auto f = reinterpret_cast<fn_get_viewport>(vtable_slot(g_device, 41));
    return f ? f(d3d_device_, out) : -1;
}

long dev_GetRenderState(DWORD state, DWORD* out) {
    auto f = reinterpret_cast<fn_get_render_state>(vtable_slot(g_device, 51));
    return f ? f(d3d_device_, state, out) : -1;
}

long dev_SetRenderState(DWORD state, DWORD value) {
    auto f = reinterpret_cast<fn_set_render_state>(vtable_slot(g_device, 50));
    return f ? f(d3d_device_, state, value) : -1;
}

long dev_GetVertexShader(DWORD* out) {
    auto f = reinterpret_cast<fn_get_vertex_shader>(vtable_slot(g_device, 77));
    return f ? f(d3d_device_, out) : -1;
}

long dev_SetVertexShader(DWORD value) {
    auto f = reinterpret_cast<fn_set_vertex_shader>(vtable_slot(g_device, 76));
    return f ? f(d3d_device_, value) : -1;
}

long dev_GetTexture(DWORD stage, IDirect3DBaseTexture8** out) {
    auto f = reinterpret_cast<fn_get_texture>(vtable_slot(g_device, 60));
    return f ? f(d3d_device_, stage, reinterpret_cast<void**>(out)) : -1;
}

long dev_SetTexture(DWORD stage, void* texture) {
    auto f = reinterpret_cast<fn_set_texture>(vtable_slot(g_device, 61));
    return f ? f(d3d_device_, stage, texture) : -1;
}

long dev_DrawPrimitiveUP(DWORD type, unsigned count, void const* data, unsigned stride) {
    auto f = reinterpret_cast<fn_draw_up>(vtable_slot(g_device, 72));
    return f ? f(d3d_device_, type, count, data, stride) : -1;
}

using fn_get_stream = long(__stdcall*)(void*, UINT, void**, UINT*);
using fn_set_stream = long(__stdcall*)(void*, UINT, void*, UINT);
using fn_release = unsigned long(__stdcall*)(void*);

long dev_GetStreamSource(UINT number, void** buffer, UINT* stride) {
    auto f = reinterpret_cast<fn_get_stream>(vtable_slot(g_device, 84));
    return f ? f(d3d_device_, number, buffer, stride) : -1;
}

long dev_SetStreamSource(UINT number, void* buffer, UINT stride) {
    auto f = reinterpret_cast<fn_set_stream>(vtable_slot(g_device, 83));
    return f ? f(d3d_device_, number, buffer, stride) : -1;
}

void* saved_stream_ = nullptr;
UINT saved_stride_ = 0;
bool saved_stream_ok_ = false;

D3DMATRIX cached_view_ {};
D3DMATRIX cached_projection_ {};
D3DMATRIX cached_view_projection_ {};
bool projection_matrices_valid_ = false;

DWORD saved_shader_ = 0;
DWORD saved_alpha_ = 0;
DWORD saved_src_ = 0;
DWORD saved_dest_ = 0;
DWORD saved_z_ = 0;
DWORD saved_lighting_ = 0;
DWORD saved_cull_ = 0;
DWORD saved_zfunc_ = 0;
DWORD saved_zwrite_ = 0;
DWORD saved_fog_ = 0;

IDirect3DBaseTexture8* saved_texture_ = nullptr;
bool draw_state_active_ = false;

DrawVertex batch_vertices_[max_batch_vertices_] {};
int batch_vertex_count_ = 0;

bool refresh_projection_matrices() {
    if (!d3d_device_) {
        return false;
    }

    if (dev_GetTransform(2, &cached_view_) < 0 || dev_GetTransform(3, &cached_projection_) < 0) {
        projection_matrices_valid_ = false;
        return false;
    }

    for (int row = 0; row < 4; ++row) {
        for (int column = 0; column < 4; ++column) {
            cached_view_projection_.m[row][column] =
                cached_view_.m[row][0] * cached_projection_.m[0][column]
                + cached_view_.m[row][1] * cached_projection_.m[1][column]
                + cached_view_.m[row][2] * cached_projection_.m[2][column]
                + cached_view_.m[row][3] * cached_projection_.m[3][column];
        }
    }

    projection_matrices_valid_ = true;
    return true;
}
float ring_cos_[ring_slices_ + 1] {};
float ring_sin_[ring_slices_ + 1] {};

void build_tables() {
    for (int i = 0; i <= ring_slices_; ++i) {
        float const angle = 6.28318530718f * static_cast<float>(i) / static_cast<float>(ring_slices_);
        ring_cos_[i] = std::cos(angle);
        ring_sin_[i] = std::sin(angle);
    }
}

void flush_batch();

#if !defined(TARGETRING_CAMERA_FADE)
#define TARGETRING_CAMERA_FADE 1
#endif

// Set once per ring so every element fades on the side away from the camera.
float g_fade_hub = 0.0f;
float g_fade_span = 1.0f;

float distance_fade(float distance) {
#if TARGETRING_CAMERA_FADE
    if (g_fade_span <= 0.0f) {
        return 1.0f;
    }

    float t = (distance - g_fade_hub) / g_fade_span;
    t = std::fmax(0.0f, std::fmin(1.0f, t));
    return 1.0f - (1.0f - kRearFade) * std::pow(t, kFadeCurve);
#else
    (void)distance;
    return 1.0f;
#endif
}

struct Segment {
    float u0;
    float v0;
    float u1;
    float v1;
};

void rune_stroke(const Position& centre, float seat, float at_angle, float face_angle, float scale,
    float u0, float v0, float u1, float v1, float thick,
    const D3DVIEWPORT8& viewport, DWORD color);

bool emit_quad(const Position& a, const Position& b, const Position& c, const Position& d,
    const D3DVIEWPORT8& viewport, DWORD color);

DWORD scale_alpha(DWORD color, float scale) {
    const float alpha = static_cast<float>((color >> 24) & 0xFF) * scale;
    const DWORD clamped = static_cast<DWORD>(std::fmax(0.0f, std::fmin(255.0f, alpha)) + 0.5f);
    return (clamped << 24) | (color & 0x00FFFFFF);
}

// FFXI world coordinates are x/y on the ground plane with z as height; D3D wants
// x/z on the ground with y up.
bool world_to_screen(const Position& point, const D3DVIEWPORT8& viewport,
    float& screen_x, float& screen_y, float& screen_rhw, float& screen_z) {
    if (!projection_matrices_valid_) {
        return false;
    }

    const D3DMATRIX& vp = cached_view_projection_;
    const float d3d_x = point.east;
    const float d3d_y = point.height;
    const float d3d_z = point.north;

    const float clip_x = d3d_x * vp.m[0][0] + d3d_y * vp.m[1][0]
        + d3d_z * vp.m[2][0] + vp.m[3][0];
    const float clip_y = d3d_x * vp.m[0][1] + d3d_y * vp.m[1][1]
        + d3d_z * vp.m[2][1] + vp.m[3][1];
    const float clip_z = d3d_x * vp.m[0][2] + d3d_y * vp.m[1][2]
        + d3d_z * vp.m[2][2] + vp.m[3][2];
    const float clip_w = d3d_x * vp.m[0][3] + d3d_y * vp.m[1][3]
        + d3d_z * vp.m[2][3] + vp.m[3][3];

    if (std::fabs(clip_w) <= 0.0001f) {
        return false;
    }

    const float ndc_x = clip_x / clip_w;
    const float ndc_y = clip_y / clip_w;
    if (clip_w < 0.0f || ndc_x < -4.0f || ndc_x > 4.0f || ndc_y < -4.0f || ndc_y > 4.0f) {
        return false;
    }

    screen_x = static_cast<float>(viewport.X) + (ndc_x + 1.0f) * static_cast<float>(viewport.Width) * 0.5f;
    screen_y = static_cast<float>(viewport.Y) + (1.0f - ndc_y) * static_cast<float>(viewport.Height) * 0.5f;
    screen_rhw = 1.0f / clip_w;
    // Pre-transformed vertices carry their own depth; leaving this at 0 puts
    // every vertex on the near plane and the ring passes the depth test
    // against the entire world.
    screen_z = std::fmax(0.0f, std::fmin(1.0f, clip_z / clip_w));
    return true;
}

bool world_to_screen(const Position& point, const D3DVIEWPORT8& viewport,
    float& screen_x, float& screen_y, float& screen_rhw) {
    float discarded = 0.0f;
    return world_to_screen(point, viewport, screen_x, screen_y, screen_rhw, discarded);
}

bool begin_draw_state() {
    if (draw_state_active_) {
        return true;
    }

    if (!d3d_device_) {
        return false;
    }

    saved_texture_ = nullptr;
    dev_GetVertexShader(&saved_shader_);
    dev_GetRenderState(D3DRS_ALPHABLENDENABLE, &saved_alpha_);
    dev_GetRenderState(D3DRS_SRCBLEND, &saved_src_);
    dev_GetRenderState(D3DRS_DESTBLEND, &saved_dest_);
    dev_GetRenderState(D3DRS_ZENABLE, &saved_z_);
    dev_GetRenderState(D3DRS_LIGHTING, &saved_lighting_);
    dev_GetRenderState(D3DRS_CULLMODE, &saved_cull_);
    dev_GetRenderState(D3DRS_ZFUNC, &saved_zfunc_);
    dev_GetRenderState(D3DRS_ZWRITEENABLE, &saved_zwrite_);
    dev_GetRenderState(D3DRS_FOGENABLE, &saved_fog_);
    dev_GetTexture(0, &saved_texture_);
    saved_stream_ = nullptr;
    saved_stride_ = 0;
    saved_stream_ok_ = dev_GetStreamSource(0, &saved_stream_, &saved_stride_) >= 0;
    if (!saved_stream_ok_) {
        saved_stream_ = nullptr;
    }

    dev_SetTexture(0, nullptr);
    dev_SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev_SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev_SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
    // Inside draw_scene the depth buffer is still bound, unlike PostRender, so
    // the ring can be occluded by real geometry. Depth writes stay off so we do
    // not disturb anything the game draws afterwards.
    dev_SetRenderState(D3DRS_ZENABLE, TRUE);
    dev_SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    dev_SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev_SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev_SetRenderState(D3DRS_LIGHTING, FALSE);
    dev_SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev_SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev_SetVertexShader(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);

    draw_state_active_ = true;
    return true;
}

void end_draw_state() {
    if (!draw_state_active_ || !d3d_device_) {
        return;
    }

    dev_SetTexture(0, saved_texture_);
    if (saved_texture_) {
        saved_texture_->Release();
        saved_texture_ = nullptr;
    }
    dev_SetRenderState(D3DRS_ALPHABLENDENABLE, saved_alpha_);
    dev_SetRenderState(D3DRS_SRCBLEND, saved_src_);
    dev_SetRenderState(D3DRS_DESTBLEND, saved_dest_);
    dev_SetRenderState(D3DRS_ZENABLE, saved_z_);
    dev_SetRenderState(D3DRS_LIGHTING, saved_lighting_);
    dev_SetRenderState(D3DRS_CULLMODE, saved_cull_);
    dev_SetRenderState(D3DRS_ZFUNC, saved_zfunc_);
    dev_SetRenderState(D3DRS_ZWRITEENABLE, saved_zwrite_);
    dev_SetRenderState(D3DRS_FOGENABLE, saved_fog_);
    dev_SetVertexShader(saved_shader_);
    if (saved_stream_ok_) {
        dev_SetStreamSource(0, saved_stream_, saved_stride_);
        if (saved_stream_) {
            auto release = reinterpret_cast<fn_release>(
                vtable_slot(reinterpret_cast<std::uintptr_t>(saved_stream_), 2));
            if (release) {
                release(saved_stream_);
            }
        }
    }
    saved_stream_ = nullptr;
    saved_stream_ok_ = false;
    draw_state_active_ = false;
}

void append_batch(const DrawVertex* vertices, int count) {
    if (count <= 0 || count > max_batch_vertices_) {
        return;
    }

    if (batch_vertex_count_ + count > max_batch_vertices_) {
        flush_batch();
    }

    std::memcpy(batch_vertices_ + batch_vertex_count_, vertices,
        static_cast<std::size_t>(count) * sizeof(DrawVertex));
    batch_vertex_count_ += count;
}

void flush_batch() {
    if (batch_vertex_count_ < 3 || !d3d_device_) {
        batch_vertex_count_ = 0;
        return;
    }

    dev_DrawPrimitiveUP(D3DPT_TRIANGLELIST,
        static_cast<UINT>(batch_vertex_count_ / 3), batch_vertices_, sizeof(DrawVertex));
    batch_vertex_count_ = 0;
}

// Ring vertices share one ground plane, so the caller folds the constant height
// row of the view-projection into const_x..const_w once instead of per point.
bool project_flat(float d3d_x, float d3d_z,
    float const_x, float const_y, float const_z, float const_w,
    const D3DVIEWPORT8& viewport,
    float& screen_x, float& screen_y, float& screen_rhw, float& screen_z) {
    const D3DMATRIX& vp = cached_view_projection_;

    const float clip_x = d3d_x * vp.m[0][0] + d3d_z * vp.m[2][0] + const_x;
    const float clip_y = d3d_x * vp.m[0][1] + d3d_z * vp.m[2][1] + const_y;
    const float clip_z = d3d_x * vp.m[0][2] + d3d_z * vp.m[2][2] + const_z;
    const float clip_w = d3d_x * vp.m[0][3] + d3d_z * vp.m[2][3] + const_w;

    if (std::fabs(clip_w) <= 0.0001f) {
        return false;
    }

    const float ndc_x = clip_x / clip_w;
    const float ndc_y = clip_y / clip_w;
    if (clip_w < 0.0f || ndc_x < -4.0f || ndc_x > 4.0f || ndc_y < -4.0f || ndc_y > 4.0f) {
        return false;
    }

    screen_x = static_cast<float>(viewport.X) + (ndc_x + 1.0f) * static_cast<float>(viewport.Width) * 0.5f;
    screen_y = static_cast<float>(viewport.Y) + (1.0f - ndc_y) * static_cast<float>(viewport.Height) * 0.5f;
    screen_rhw = 1.0f / clip_w;
    screen_z = std::fmax(0.0f, std::fmin(1.0f, clip_z / clip_w));
    return true;
}

void draw_ground_ring(const Position& centre, float radius,
    float band_width, const D3DVIEWPORT8& viewport, DWORD color) {
    if (radius <= 0.0f) {
        return;
    }

    const float inner_radius = std::fmax(radius - band_width * 0.5f, 0.01f);
    const float outer_radius = radius + band_width * 0.5f;

    const Position hub {centre.east, centre.north, centre.height - kGroundClearance};

    float hub_x = 0.0f;
    float hub_y = 0.0f;
    float hub_rhw = 1.0f;
    if (!world_to_screen(hub, viewport, hub_x, hub_y, hub_rhw) || hub_rhw <= 0.0f) {
        return;
    }

    const D3DMATRIX& vp = cached_view_projection_;
    const float const_x = hub.height * vp.m[1][0] + vp.m[3][0];
    const float const_y = hub.height * vp.m[1][1] + vp.m[3][1];
    const float const_z = hub.height * vp.m[1][2] + vp.m[3][2];
    const float const_w = hub.height * vp.m[1][3] + vp.m[3][3];

    float inner_z[ring_slices_ + 1] {};
    float outer_z[ring_slices_ + 1] {};
    float inner_w[ring_slices_ + 1] {};
    float outer_w[ring_slices_ + 1] {};
    float inner_x[ring_slices_ + 1] {};
    float inner_y[ring_slices_ + 1] {};
    float outer_x[ring_slices_ + 1] {};
    float outer_y[ring_slices_ + 1] {};
    DWORD inner_color[ring_slices_ + 1] {};
    DWORD outer_color[ring_slices_ + 1] {};
    bool resolved[ring_slices_ + 1] {};

    for (int i = 0; i <= ring_slices_; ++i) {
        const float cos_a = ring_cos_[i];
        const float sin_a = ring_sin_[i];

        float inner_rhw = 1.0f;
        float outer_rhw = 1.0f;

        const bool inner_ok = project_flat(hub.east + inner_radius * cos_a,
            hub.north + inner_radius * sin_a, const_x, const_y, const_z, const_w,
            viewport, inner_x[i], inner_y[i], inner_rhw, inner_z[i]);
        const bool outer_ok = project_flat(hub.east + outer_radius * cos_a,
            hub.north + outer_radius * sin_a, const_x, const_y, const_z, const_w,
            viewport, outer_x[i], outer_y[i], outer_rhw, outer_z[i]);
        inner_w[i] = inner_rhw;
        outer_w[i] = outer_rhw;

        resolved[i] = inner_ok && outer_ok && inner_rhw > 0.0f && outer_rhw > 0.0f;
        if (!resolved[i]) {
            continue;
        }

        inner_color[i] = inner_rhw > 0.0f
            ? scale_alpha(color, distance_fade(1.0f / inner_rhw)) : color;
        outer_color[i] = outer_rhw > 0.0f
            ? scale_alpha(color, distance_fade(1.0f / outer_rhw)) : color;
    }

    DrawVertex quad[6] {};
    for (int i = 0; i < ring_slices_; ++i) {
        if (!resolved[i] || !resolved[i + 1]) {
            continue;
        }

        if (((inner_color[i] | outer_color[i] | inner_color[i + 1] | outer_color[i + 1])
            & 0xFF000000u) == 0) {
            continue;
        }

        quad[0] = {inner_x[i], inner_y[i], inner_z[i], inner_w[i], inner_color[i]};
        quad[1] = {outer_x[i], outer_y[i], outer_z[i], outer_w[i], outer_color[i]};
        quad[2] = {inner_x[i + 1], inner_y[i + 1], inner_z[i + 1], inner_w[i + 1], inner_color[i + 1]};
        quad[3] = {inner_x[i + 1], inner_y[i + 1], inner_z[i + 1], inner_w[i + 1], inner_color[i + 1]};
        quad[4] = {outer_x[i], outer_y[i], outer_z[i], outer_w[i], outer_color[i]};
        quad[5] = {outer_x[i + 1], outer_y[i + 1], outer_z[i + 1], outer_w[i + 1], outer_color[i + 1]};

        append_batch(quad, 6);
    }
}

std::uintptr_t g_entity_array = 0;
bool g_entity_array_resolved = false;

// mov edx,[esi+0xC] / mov eax,[edx+ebp] / mov eax,[eax*4+imm32] -- the trailing
// imm32 is the array base itself, not a pointer to it.
std::uintptr_t entity_array() {
    if (g_entity_array_resolved) {
        return g_entity_array;
    }

    g_entity_array_resolved = true;

    static unsigned char const pattern[] = {
        0x8B, 0x56, 0x0C, 0x8B, 0x04, 0x2A, 0x8B, 0x04, 0x85,
    };
    static char const mask[] = "xxxxxxxxx";

    std::uintptr_t const match = scan_module("FFXiMain.dll", pattern, mask, sizeof(pattern));
    if (match == 0) {
        return 0;
    }

    std::uint32_t base = 0;
    if (!span_readable(match + sizeof(pattern), sizeof(base))) {
        return 0;
    }

    std::memcpy(&base, reinterpret_cast<void const*>(match + sizeof(pattern)), sizeof(base));
    if (!span_readable(base, sizeof(std::uintptr_t) * kMaxIndex)) {
        return 0;
    }

    g_entity_array = base;
    return g_entity_array;
}

bool live_position(DWORD index, Position& out, float* heading_out) {
    std::uintptr_t const base = entity_array();
    if (base == 0 || index == 0 || index >= kMaxIndex) {
        return false;
    }

    std::uintptr_t const slot = base + static_cast<std::uintptr_t>(index) * sizeof(std::uintptr_t);
    if (!span_readable(slot, sizeof(std::uintptr_t))) {
        return false;
    }

    std::uintptr_t entity = 0;
    std::memcpy(&entity, reinterpret_cast<void const*>(slot), sizeof(entity));
    if (entity == 0) {
        return false;
    }

    float coords[3] {};
    bool have = false;

    unsigned char target_type = 0;
    if (span_readable(entity + kEntityTargetType, sizeof(target_type))) {
        std::memcpy(&target_type, reinterpret_cast<void const*>(entity + kEntityTargetType),
            sizeof(target_type));
    }

    const bool is_object = target_type == kTargetTypeObject;
    if (is_object && g_object_mode == 1) {
        return false;
    }

    const std::uintptr_t position_field = (is_object && g_object_mode == 0)
        ? kDisplayPosition : kDisplayNameplateBase;

    if (span_readable(entity + kEntityDisplayPtr, sizeof(std::uintptr_t))) {
        std::uintptr_t display = 0;
        std::memcpy(&display, reinterpret_cast<void const*>(entity + kEntityDisplayPtr), sizeof(display));
        if (display != 0 && span_readable(display + position_field, sizeof(float) * 3)) {
            std::memcpy(coords, reinterpret_cast<void const*>(display + position_field),
                sizeof(coords));
            have = true;

            if (heading_out && span_readable(display + kDisplayHeading, sizeof(float))) {
                float heading = 0.0f;
                std::memcpy(&heading, reinterpret_cast<void const*>(display + kDisplayHeading),
                    sizeof(heading));
                if (std::isfinite(heading)) {
                    *heading_out = heading;
                }
            }
        }
    }

    if (!have) {
        if (!span_readable(entity + kEntityDisplayPos, sizeof(float) * 3)) {
            return false;
        }

        std::memcpy(coords, reinterpret_cast<void const*>(entity + kEntityDisplayPos), sizeof(coords));
    }

    if (!std::isfinite(coords[0]) || !std::isfinite(coords[1]) || !std::isfinite(coords[2])
        || std::fabs(coords[0]) > 10000.0f || std::fabs(coords[1]) > 10000.0f
        || std::fabs(coords[2]) > 10000.0f) {
        return false;
    }

    out.east = coords[0];
    out.height = coords[1];
    out.north = coords[2];
    return true;
}

// Only reached when the entity array cannot supply a live position. Lua's
// coordinates are the server-side value (~2 Hz), so they are extrapolated by
// velocity between samples rather than used raw.
Position smooth_ring_position(DWORD index, Position const& target) {
    if (index == 0 || index >= kMaxIndex) {
        return target;
    }

    MotionState& state = g_motion[index];
    DWORD const now = GetTickCount();

    float dt = 0.016f;
    if (state.initialized && state.last_ms != 0 && now > state.last_ms) {
        dt = static_cast<float>(now - state.last_ms) * 0.001f;
        dt = std::fmin(std::fmax(dt, 0.001f), 0.05f);
    }

    if (!state.initialized) {
        state.pos = target;
        state.initialized = true;
        state.last_ms = now;
        return state.pos;
    }

    if (g_samples_fresh) {
        if (dt > 0.0f) {
            state.velocity.east = (target.east - state.pos.east) / dt;
            state.velocity.north = (target.north - state.pos.north) / dt;
            state.velocity.height = (target.height - state.pos.height) / dt;
        }

        state.pos = target;
        state.last_ms = now;
        return state.pos;
    }

    Position predicted = state.pos;
    predicted.east += state.velocity.east * dt;
    predicted.north += state.velocity.north * dt;
    predicted.height += state.velocity.height * dt;

    state.pos.east = predicted.east + (target.east - predicted.east) * (1.0f - kSmoothBlend);
    state.pos.north = predicted.north + (target.north - predicted.north) * (1.0f - kSmoothBlend);
    state.pos.height = predicted.height + (target.height - predicted.height) * (1.0f - kSmoothBlend);
    state.last_ms = now;
    return state.pos;
}

// A flat triangle on the ground just outside the ring, pointing along the
// entity's heading. Built in world space so it foreshortens with the ring.
void draw_facing_arrow(const Position& centre, float radius, float heading,
    const D3DVIEWPORT8& viewport, DWORD color) {
    const float fx = std::cos(heading);
    const float fy = std::sin(heading);
    const float sx = -fy;
    const float sy = fx;
    const float height = centre.height - kGroundClearance;

    auto point = [&](float forward, float side) {
        return Position{
            centre.east + fx * radius * forward + sx * radius * side,
            centre.north + fy * radius * forward + sy * radius * side,
            height,
        };
    };

    const Position tip = point(kArrowTip, 0.0f);
    const Position left = point(kArrowBase, kArrowHalf);
    const Position right = point(kArrowBase, -kArrowHalf);
    const Position notch = point(kArrowNotch, 0.0f);

    emit_quad(tip, left, notch, notch, viewport, color);
    emit_quad(tip, notch, right, right, viewport, color);

}

bool emit_quad(const Position& a, const Position& b, const Position& c, const Position& d,
    const D3DVIEWPORT8& viewport, DWORD color) {
    const Position corners[4] = {a, b, c, d};
    DrawVertex screen[4] {};

    for (int i = 0; i < 4; ++i) {
        float rhw = 1.0f;
        float depth = 0.0f;
        if (!world_to_screen(corners[i], viewport, screen[i].x, screen[i].y, rhw, depth)) {
            return false;
        }

        screen[i].z = depth;
        screen[i].rhw = rhw;
        screen[i].color = rhw > 0.0f
            ? scale_alpha(color, distance_fade(1.0f / rhw))
            : color;
    }

    DrawVertex quad[6] = {
        screen[0], screen[1], screen[2],
        screen[0], screen[2], screen[3],
    };
    append_batch(quad, 6);
    return true;
}

// Runes are laid out in a local 2D frame: u runs radially outward from the
// channel centre, v runs tangentially. That keeps the glyph upright relative to
// the ring no matter where it sits, and lets the shape be written as plain
// line segments.
void rune_stroke(const Position& centre, float seat, float at_angle, float face_angle, float scale,
    float u0, float v0, float u1, float v1, float thick,
    const D3DVIEWPORT8& viewport, DWORD color) {
    const float px = std::cos(at_angle);
    const float py = std::sin(at_angle);
    const float ox = std::cos(face_angle);
    const float oy = std::sin(face_angle);
    const float tx = -oy;
    const float ty = ox;
    const float height = centre.height - kGroundClearance;

    const float du = (u1 - u0) * scale;
    const float dv = (v1 - v0) * scale;
    const float length = std::sqrt(du * du + dv * dv);
    if (length <= 0.0001f) {
        return;
    }

    const float nu = -dv / length * thick * scale * 0.5f;
    const float nv = du / length * thick * scale * 0.5f;

    auto point = [&](float u, float v) {
        return Position{
            centre.east + px * seat + ox * u + tx * v,
            centre.north + py * seat + oy * u + ty * v,
            height,
        };
    };

    emit_quad(
        point(u0 * scale + nu, v0 * scale + nv),
        point(u1 * scale + nu, v1 * scale + nv),
        point(u1 * scale - nu, v1 * scale - nv),
        point(u0 * scale - nu, v0 * scale - nv),
        viewport, color);
}

// Outlined diamond at the tail with a double chevron ahead of it, drawn in a
// frame aligned to the entity's facing rather than to its own position, so both
// flank runes point the same way.
void draw_ring_marker(const Position& centre, float radius, float at_angle, float face_angle,
    const D3DVIEWPORT8& viewport, DWORD color) {
    const float seat = radius * (1.0f + kInnerScale) * 0.5f;
    const float scale = radius * kRuneSize;
    const float thick = 0.20f;

    static const Segment glyph[] = {
        {-1.55f,  0.00f, -1.10f,  0.42f},
        {-1.10f,  0.42f, -0.65f,  0.00f},
        {-0.65f,  0.00f, -1.10f, -0.42f},
        {-1.10f, -0.42f, -1.55f,  0.00f},

        {-0.35f, -0.70f,  0.30f,  0.00f},
        { 0.30f,  0.00f, -0.35f,  0.70f},

        { 0.45f, -0.70f,  1.10f,  0.00f},
        { 1.10f,  0.00f,  0.45f,  0.70f},
    };

    for (Segment const& segment : glyph) {
        rune_stroke(centre, seat, at_angle, face_angle, scale,
            segment.u0, segment.v0, segment.u1, segment.v1, thick, viewport, color);
    }
}

void draw_all_rings() {
    if (!d3d_device_) {
        return;
    }

    static Ring rings[kMaxRings];
    int count = 0;
    unsigned long gen = 0;
    AcquireSRWLockShared(&g_ring_lock);
    count = g_ring_count;
    if (count > kMaxRings) {
        count = kMaxRings;
    }
    for (int i = 0; i < count; ++i) {
        rings[i] = g_rings[i];
    }
    gen = g_ring_gen;
    ReleaseSRWLockShared(&g_ring_lock);
    if (count <= 0) {
        return;
    }

    D3DVIEWPORT8 viewport {};
    if (dev_GetViewport(&viewport) < 0 || viewport.Width == 0 || viewport.Height == 0) {
        return;
    }

    if (!refresh_projection_matrices()) {
        return;
    }

    if (!begin_draw_state()) {
        return;
    }

    batch_vertex_count_ = 0;

    DWORD const tick_count = GetTickCount();

    for (int i = 0; i < count && i < kMaxRings; ++i) {
        Ring const& ring = rings[i];
        if (!ring.active || ring.radius <= 0.0f) {
            continue;
        }

        Position centre {};
        Kept& kept = g_kept[i];
        if (kept.index != ring.index || kept.gen != gen) {
            kept = Kept {ring.index, gen, ring.heading, ring.has_heading};
        }
        struct {
            float heading;
            bool has_heading;
        } live {kept.heading, kept.has_heading};
        float heading = live.heading;
        if (live_position(ring.index, centre, &heading)) {
            live.heading = heading;
            live.has_heading = true;
        } else {
            centre = smooth_ring_position(ring.index, ring.centre);
        }
        kept.heading = live.heading;
        kept.has_heading = live.has_heading;

        const bool marked = live.has_heading;
        // FFXI's third ground coordinate increases southward, so a heading taken
        // from the game mirrors across the east/west axis in our (east, north)
        // ring space. Negating it corrects north/south and leaves east/west alone.
        const float aim = -live.heading;

        // Shallow pulse; one cycle every few seconds.
        const float phase = static_cast<float>(tick_count % kPulsePeriodMs)
            / static_cast<float>(kPulsePeriodMs);
        const float pulse = 1.0f - kPulseDepth * 0.5f
            * (1.0f - std::cos(phase * kTwoPi));

        {
            const Position hub {centre.east, centre.north, centre.height - kGroundClearance};
            float hx = 0.0f;
            float hy = 0.0f;
            float hrhw = 1.0f;
            if (world_to_screen(hub, viewport, hx, hy, hrhw) && hrhw > 0.0f) {
                g_fade_hub = 1.0f / hrhw;
                g_fade_span = ring.radius;
            } else {
                g_fade_span = 0.0f;
            }
        }

        const DWORD bright = scale_alpha(ring.color, 0.95f * pulse);
        const DWORD soft = scale_alpha(ring.color, 0.55f * pulse);

        // Glow sits in the channel between the two rings, not on the bright one.
        const float band_inner = ring.radius * kInnerScale;
        const float band_outer = ring.radius;
        const float band_mid = (band_inner + band_outer) * 0.5f;
        draw_ground_ring(centre, band_mid, (band_outer - band_inner) * kGlowBand,
            viewport, scale_alpha(ring.color, kGlowAlpha * pulse));
        draw_ground_ring(centre, ring.radius, ring.radius * kMainBand, viewport, bright);
        draw_ground_ring(centre, ring.radius * kInnerScale, ring.radius * kInnerBand,
            viewport, soft);

        if (marked) {
            draw_facing_arrow(centre, ring.radius, aim, viewport, bright);
            draw_ring_marker(centre, ring.radius, aim + 1.57079632679f, aim, viewport, bright);
            draw_ring_marker(centre, ring.radius, aim - 1.57079632679f, aim, viewport, bright);
        }
    }

    flush_batch();
    end_draw_state();
    g_samples_fresh = false;
}

// FFXI does not keep the D3D8 device anywhere reachable by signature, but the
// renderer holds d3d8 resources, and every IDirect3DResource8 can hand back its
// creator via GetDevice at vtable slot 3. Scanning for a resource and asking it
// is far more reliable than trying to recognise the device by its vtable.
// A wrapper chain can leave the resources in d3d8.dll while the device object
// itself lives in another module, so same-module is treated as confirmation
// rather than a requirement. Anything else has to look structurally like a
// device: the four slots we actually call must resolve to real code.
bool plausible_device_vtable(std::uintptr_t vtable) {
    if (!span_readable(vtable, sizeof(std::uintptr_t) * kDeviceVtableEntries)) {
        return false;
    }

    static int const probes[] = { 2, 35, 41, 72 };
    for (int slot : probes) {
        std::uintptr_t entry = 0;
        std::memcpy(&entry,
            reinterpret_cast<void const*>(vtable + static_cast<std::uintptr_t>(slot) * sizeof(std::uintptr_t)),
            sizeof(entry));
        if (entry == 0) {
            return false;
        }

        MEMORY_BASIC_INFORMATION region {};
        if (!VirtualQuery(reinterpret_cast<void const*>(entry), &region, sizeof(region))
            || region.State != MEM_COMMIT
            || !page_executable(region.Protect)) {
            return false;
        }
    }

    return true;
}

constexpr std::size_t kMaxD3DModules = 8;

struct D3DModuleRange {
    std::uintptr_t base;
    std::size_t size;
};

GUID const kIidDevice8 =
    { 0x7385E5DF, 0x8FE8, 0x41D5, { 0x86, 0xB6, 0xD7, 0xB4, 0x85, 0x47, 0xB6, 0xCF } };
GUID const kIidBaseTexture8 =
    { 0xB4211CFA, 0x51B9, 0x4A9F, { 0xAB, 0x78, 0xDB, 0x99, 0xB2, 0xBB, 0x67, 0x8E } };
GUID const kIidTexture8 =
    { 0xE4CDD575, 0x2866, 0x4F01, { 0xB1, 0x2E, 0x7E, 0xEC, 0xE1, 0xEC, 0x93, 0x58 } };
GUID const kIidSurface8 =
    { 0xB96EEBCA, 0xB326, 0x4EA5, { 0x88, 0x2F, 0x2F, 0xF5, 0xBA, 0xE0, 0x21, 0xDD } };
GUID const kIidVertexBuffer8 =
    { 0x8AEEEAC7, 0x05F9, 0x44D4, { 0xB5, 0x91, 0x00, 0x0B, 0x0D, 0xF1, 0xCB, 0x95 } };
GUID const kIidIndexBuffer8 =
    { 0x0E689C9A, 0x053D, 0x44A0, { 0x9D, 0x92, 0xDB, 0x0E, 0x3D, 0x75, 0x0F, 0x86 } };
GUID const kIidResource8 =
    { 0x1B36BB7B, 0x09B7, 0x410A, { 0xB4, 0x45, 0x7D, 0x14, 0x30, 0xD7, 0xB3, 0x3F } };

GUID const* const kResourceIids[] = {
    &kIidBaseTexture8, &kIidTexture8, &kIidSurface8,
    &kIidVertexBuffer8, &kIidIndexBuffer8, &kIidResource8,
};

__attribute__((noinline, optimize("no-omit-frame-pointer")))
long call_com_2(void* fn, void* object, void* a) {
    long result = 0;
    __asm__ __volatile__(
        "movl %%esp, %%ebx\n\t"
        "pushl %2\n\t"
        "pushl %3\n\t"
        "call *%1\n\t"
        "movl %%ebx, %%esp\n\t"
        : "=a"(result)
        : "m"(fn), "m"(a), "m"(object)
        : "ebx", "ecx", "edx", "memory", "cc");
    return result;
}

__attribute__((noinline, optimize("no-omit-frame-pointer")))
long call_com_3(void* fn, void* object, void* a, void* b) {
    long result = 0;
    __asm__ __volatile__(
        "movl %%esp, %%ebx\n\t"
        "pushl %2\n\t"
        "pushl %3\n\t"
        "pushl %4\n\t"
        "call *%1\n\t"
        "movl %%ebx, %%esp\n\t"
        : "=a"(result)
        : "m"(fn), "m"(b), "m"(a), "m"(object)
        : "ebx", "ecx", "edx", "memory", "cc");
    return result;
}

void release_com(void* object) {
    if (!object) {
        return;
    }
    auto release = reinterpret_cast<fn_release>(
        com_slot(reinterpret_cast<std::uintptr_t>(object), 2));
    if (release) {
        release(object);
    }
}

bool query_interface(std::uintptr_t object, GUID const& iid, void*& out) {
    out = nullptr;

    void* fn = com_slot(object, 0);
    if (!fn) {
        return false;
    }

    long const hr = call_com_3(fn, reinterpret_cast<void*>(object),
        const_cast<GUID*>(&iid), &out);
    if (hr < 0 || out == nullptr) {
        out = nullptr;
        return false;
    }
    return true;
}

void owning_module_name(std::uintptr_t address, char* out, std::size_t size) {
    if (size == 0) {
        return;
    }
    out[0] = '\0';

    HMODULE module = nullptr;
    if (!GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<char const*>(address), &module)
        || !module) {
        return;
    }

    char path[MAX_PATH] {};
    if (GetModuleFileNameA(module, path, MAX_PATH) == 0) {
        return;
    }

    char const* leaf = std::strrchr(path, '\\');
    leaf = leaf ? leaf + 1 : path;
    std::snprintf(out, size, "%s", leaf);
}

std::size_t collect_d3d8_modules(D3DModuleRange* out, std::size_t capacity) {
    std::size_t count = 0;

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snapshot == INVALID_HANDLE_VALUE) {
        return 0;
    }

    MODULEENTRY32 entry {};
    entry.dwSize = sizeof(entry);
    if (Module32First(snapshot, &entry)) {
        do {
            if (count >= capacity) {
                break;
            }
            if (!entry.hModule || !GetProcAddress(entry.hModule, "Direct3DCreate8")) {
                continue;
            }

            std::uintptr_t base = 0;
            std::size_t size = 0;
            if (!module_range_from_handle(entry.hModule, base, size)) {
                continue;
            }

            out[count].base = base;
            out[count].size = size;
            ++count;
        } while (Module32Next(snapshot, &entry));
    }

    CloseHandle(snapshot);
    return count;
}

bool vtable_in_d3d8_module(
    std::uintptr_t vtable, D3DModuleRange const* modules, std::size_t count) {
    for (std::size_t index = 0; index < count; ++index) {
        if (vtable >= modules[index].base
            && vtable < modules[index].base + modules[index].size) {
            return true;
        }
    }
    return false;
}

bool candidate_at(
    std::uintptr_t slot, D3DModuleRange const* modules, std::size_t count,
    std::uintptr_t& object) {
    if (!span_readable(slot, sizeof(std::uintptr_t))) {
        return false;
    }

    object = 0;
    std::memcpy(&object, reinterpret_cast<void const*>(slot), sizeof(object));
    if (object == 0 || !span_readable(object, sizeof(std::uintptr_t))) {
        return false;
    }

    std::uintptr_t vtable = 0;
    std::memcpy(&vtable, reinterpret_cast<void const*>(object), sizeof(vtable));
    return vtable_in_d3d8_module(vtable, modules, count) && com_shaped(object);
}

bool adopt_device(
    void* device, char const* how, D3DModuleRange const* modules, std::size_t count) {
    std::uintptr_t const address = reinterpret_cast<std::uintptr_t>(device);
    if (!span_readable(address, sizeof(std::uintptr_t))) {
        return false;
    }

    std::uintptr_t device_vtable = 0;
    std::memcpy(&device_vtable, device, sizeof(device_vtable));
    if (!vtable_in_d3d8_module(device_vtable, modules, count)
        && !plausible_device_vtable(device_vtable)) {
        return false;
    }

    g_device = address;
    d3d_device_ = device;

    char owner[64] {};
    owning_module_name(device_vtable, owner, sizeof(owner));
    std::snprintf(g_status, sizeof(g_status), "running (%s, device in %s)",
        how, owner[0] ? owner : "unknown module");
    return true;
}

void acquire_device(std::uintptr_t renderer) {
    if (renderer == 0) {
        return;
    }

    if (renderer != g_last_renderer) {
        g_last_renderer = renderer;
        d3d_device_ = nullptr;
        g_device = 0;
        g_device_attempts = 0;
        g_device_frames = 0;
    }

    if (d3d_device_ || g_device_attempts >= kMaxDeviceAttempts) {
        return;
    }

    ++g_device_frames;
    if (g_device_attempts != 0 && (g_device_frames % kDeviceRetryFrames) != 0) {
        return;
    }

    ++g_device_attempts;

    D3DModuleRange modules[kMaxD3DModules] {};
    std::size_t const module_count = collect_d3d8_modules(modules, kMaxD3DModules);
    if (module_count == 0) {
        std::snprintf(g_status, sizeof(g_status), "no d3d8 implementation found");
        return;
    }

    // An unreadable slot is skipped rather than ending the scan; the renderer
    // has gaps and the device resource can sit past them.
    for (std::size_t offset = 0; offset + 4 <= kRendererScanWindow; offset += 4) {
        std::uintptr_t object = 0;
        if (!candidate_at(renderer + offset, modules, module_count, object)) {
            continue;
        }

        void* device = nullptr;
        if (!query_interface(object, kIidDevice8, device)) {
            continue;
        }

        bool const adopted = adopt_device(device, "direct", modules, module_count);
        release_com(device);
        if (adopted) {
            return;
        }
    }

    for (std::size_t offset = 0; offset + 4 <= kRendererScanWindow; offset += 4) {
        std::uintptr_t object = 0;
        if (!candidate_at(renderer + offset, modules, module_count, object)) {
            continue;
        }

        bool confirmed = false;
        for (GUID const* iid : kResourceIids) {
            void* resource = nullptr;
            if (query_interface(object, *iid, resource)) {
                release_com(resource);
                confirmed = true;
                break;
            }
        }
        if (!confirmed) {
            continue;
        }

        void* get_device = com_slot(object, 3);
        if (!get_device) {
            continue;
        }

        void* device = nullptr;
        long const hr = call_com_2(get_device, reinterpret_cast<void*>(object), &device);
        if (hr < 0 || !device) {
            continue;
        }

        bool const adopted = adopt_device(device, "resource", modules, module_count);
        release_com(device);
        if (adopted) {
            return;
        }
    }

    std::snprintf(g_status, sizeof(g_status), "device not found in renderer (try %lu)",
        g_device_attempts);
}

// Called from inside draw_scene, depth buffer still bound.
void SCENEHOOK_ALIGN_STACK __cdecl scene_draw(void* user, void* renderer, void* device) {
    (void)user;
    (void)device;

    g_renderer = reinterpret_cast<std::uintptr_t>(renderer);

    acquire_device(g_renderer);
    draw_all_rings();
}

bool install_hook() {
    if (!g_bus) {
        g_bus = scenehook_attach();
    }

    if (!g_bus) {
        std::snprintf(g_status, sizeof(g_status),
            "scene hook unavailable (another addon may be built against a different ABI)");
        return false;
    }

    if (!scenehook_ensure_hook(g_bus)) {
        std::snprintf(g_status, sizeof(g_status), "%s", g_bus->status);
        return false;
    }

    if (g_bus_slot < 0) {
        g_bus_slot = scenehook_register(g_bus, &scene_draw, nullptr);
        if (g_bus_slot < 0) {
            std::snprintf(g_status, sizeof(g_status), "scene hook is full");
            return false;
        }
    }

    scenehook_set_enabled(g_bus, g_bus_slot, true);
    std::snprintf(g_status, sizeof(g_status), "running");
    return true;
}

// The patch is shared and is never removed. 3.0.3 (SceneHook v2.1): the slot
// is released here, with the wait for a frame still inside the stub, since
// this runs from Lua's unload (and //tr off) where waiting is allowed; before,
// the slot was only disabled here and released in DllMain, which can't wait.
// install_hook() registers again on the next start.
bool remove_hook() {
    AcquireSRWLockExclusive(&g_ring_lock);
    g_ring_count = 0;
    ReleaseSRWLockExclusive(&g_ring_lock);
    if (g_bus && g_bus_slot >= 0) {
        scenehook_unregister(g_bus, g_bus_slot, true);
        g_bus_slot = -1;
    }
    std::snprintf(g_status, sizeof(g_status), "stopped");
    return true;
}

int __cdecl lua_start(lua_State* L) {
    install_hook();
    g_lua.pushstring(L, g_status);
    return 1;
}

int __cdecl lua_stop(lua_State* L) {
    remove_hook();
    g_lua.pushstring(L, g_status);
    return 1;
}

int __cdecl lua_objects(lua_State* L) {
    g_object_mode = (g_object_mode + 1) % 3;

    static char const* const names[] = {
        "objects: display position",
        "objects: no ring",
        "objects: nameplate base",
    };

    g_lua.pushstring(L, names[g_object_mode]);
    return 1;
}

int __cdecl lua_status(lua_State* L) {
    char bus[224] {};
    scenehook_describe(g_bus, g_bus_slot, bus, sizeof(bus));

    char report[384] {};
    std::snprintf(report, sizeof(report), "%s, drawing %d ring(s) | %s",
        g_status, g_ring_count, bus);
    g_lua.pushstring(L, report);
    return 1;
}

int __cdecl lua_clear(lua_State* L) {
    AcquireSRWLockExclusive(&g_ring_lock);
    g_ring_count = 0;
    for (int i = 0; i < kMaxRings; ++i) {
        g_rings[i].active = false;
    }
    ++g_ring_gen;
    ReleaseSRWLockExclusive(&g_ring_lock);

    (void)L;
    return 0;
}

int __cdecl lua_add(lua_State* L) {
    if (g_lua.gettop(L) < 6) {
        return 0;
    }

    Ring ring {};
    ring.index = static_cast<DWORD>(g_lua.tonumber(L, 1));
    ring.centre.east = static_cast<float>(g_lua.tonumber(L, 2));
    ring.centre.north = static_cast<float>(g_lua.tonumber(L, 3));
    ring.centre.height = static_cast<float>(g_lua.tonumber(L, 4));
    ring.radius = static_cast<float>(g_lua.tonumber(L, 5));
    ring.color = static_cast<DWORD>(g_lua.tonumber(L, 6));
    ring.active = true;

    bool added = false;
    AcquireSRWLockExclusive(&g_ring_lock);
    int const slot = g_ring_count;
    if (slot >= 0 && slot < kMaxRings) {
        g_rings[slot] = ring;
        g_ring_count = slot + 1;
        added = true;
    }
    ReleaseSRWLockExclusive(&g_ring_lock);
    if (added) {
        g_samples_fresh = true;
    }
    return 0;
}

bool bind_lua() {
    if (g_lua.ready()) {
        return true;
    }

    static char const* const hosts[] = {"LuaCore.dll", "lua51.dll", "lua5.1.dll"};
    for (char const* host : hosts) {
        HMODULE module = GetModuleHandleA(host);
        if (!module) {
            continue;
        }

        g_lua.createtable = reinterpret_cast<fn_createtable>(
            reinterpret_cast<void*>(GetProcAddress(module, "lua_createtable")));
        g_lua.pushcclosure = reinterpret_cast<fn_pushcclosure>(
            reinterpret_cast<void*>(GetProcAddress(module, "lua_pushcclosure")));
        g_lua.setfield = reinterpret_cast<fn_setfield>(
            reinterpret_cast<void*>(GetProcAddress(module, "lua_setfield")));
        g_lua.pushvalue = reinterpret_cast<fn_pushvalue>(
            reinterpret_cast<void*>(GetProcAddress(module, "lua_pushvalue")));
        g_lua.pushstring = reinterpret_cast<fn_pushstring>(
            reinterpret_cast<void*>(GetProcAddress(module, "lua_pushstring")));
        g_lua.gettop = reinterpret_cast<fn_gettop>(
            reinterpret_cast<void*>(GetProcAddress(module, "lua_gettop")));
        g_lua.tonumber = reinterpret_cast<fn_tonumber>(
            reinterpret_cast<void*>(GetProcAddress(module, "lua_tonumber")));

        if (g_lua.ready()) {
            return true;
        }
    }

    return false;
}

}

extern "C" __declspec(dllexport) int __cdecl luaopen__TargetRing(lua_State* L) {
    if (!bind_lua()) {
        return 0;
    }

    build_tables();

    AcquireSRWLockExclusive(&g_ring_lock);
    g_ring_count = 0;
    ReleaseSRWLockExclusive(&g_ring_lock);
    g_samples_fresh = false;

    g_lua.createtable(L, 0, 6);

    g_lua.pushcclosure(L, lua_start, 0);
    g_lua.setfield(L, -2, "start");

    g_lua.pushcclosure(L, lua_stop, 0);
    g_lua.setfield(L, -2, "stop");

    g_lua.pushcclosure(L, lua_objects, 0);
    g_lua.setfield(L, -2, "objects");

    g_lua.pushcclosure(L, lua_status, 0);
    g_lua.setfield(L, -2, "status");

    g_lua.pushcclosure(L, lua_clear, 0);
    g_lua.setfield(L, -2, "clear");

    g_lua.pushcclosure(L, lua_add, 0);
    g_lua.setfield(L, -2, "add");

    g_lua.pushvalue(L, -1);
    g_lua.setfield(L, kGlobalsIndex, "_TargetRing");
    return 1;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_DETACH) {
        // Runs however the addon goes away, and before the image is
        // unmapped. Hands the frame to a surviving client if we own it.
        // may_wait is false: the loader lock is held here.
        scenehook_unregister(g_bus, g_bus_slot, false);
        g_bus_slot = -1;
    }

    return TRUE;
}
