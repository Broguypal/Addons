# SceneHook

A drop-in header that lets any number of Windower addons draw inside FFXI's 3D
scene at the same time.

Authored by Broguypal. BSD 3-Clause. Copy this folder into your addon and go.

## Why

`FFXiMain!draw_scene` has one prologue, so only one addon can patch it. Addons
that work around this by chaining into each other end up holding raw pointers
into modules that Lua can unload at any moment, which crashes the game.
SceneHook patches `draw_scene` once, in memory owned by nobody, and hands out
callbacks instead.

## What you get

- Load and unload addons in any order, as often as you like.
- No module pinning, so no DLL file is locked and `//lua reload` works normally.
- Every registered addon draws in the same frame; output composites naturally.
- Participants never see or reason about each other.

## Using it

Add the folder to your include path:

```cmake
target_include_directories(_MyAddon PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../SceneHook")
```

```cpp
#include "SceneHook.h"

static SceneBus* g_bus = nullptr;
static int g_slot = -1;
```

Write a draw callback. It runs inside `draw_scene` with the depth buffer still
bound, so geometry you emit is occluded by the world as you would expect.
`renderer` is FFXi's renderer pointer; `device` is best-effort and may be null,
in which case resolve your own `IDirect3DDevice8` from `renderer`.

```cpp
void SCENEHOOK_ALIGN_STACK __cdecl my_draw(void* user, void* renderer, void* device) {
    // draw whatever you like
}
```

Join the hook when your module starts:

```cpp
g_bus = scenehook_attach();
if (g_bus && scenehook_ensure_hook(g_bus) && g_slot < 0) {
    g_slot = scenehook_register(g_bus, &my_draw, nullptr);
}
```

`scenehook_ensure_hook` installs the patch if it is not already there. It is
cheap and safe to call from every module on every load; only the first caller
does any work.

Stop drawing without leaving:

```cpp
scenehook_set_enabled(g_bus, g_slot, false);
```

Leave, from your own shutdown (the function your Lua calls on `unload`), with
the wait:

```cpp
if (g_bus && g_slot >= 0) {
    scenehook_unregister(g_bus, g_slot, true);
    g_slot = -1;
}
```

`true` waits, up to a second, for a frame that is still inside the stub before
your module can unmap (v2.1). Register again on your next start. Keep the
`DllMain` call below as well: it is the backstop that runs however the addon
goes away, and it cannot wait.

Leave, from `DllMain`, unconditionally:

```cpp
BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_DETACH) {
        scenehook_unregister(g_bus, g_slot, false);
        g_slot = -1;
    }
    return TRUE;
}
```

**This call is the one that must not be skipped.** `DLL_PROCESS_DETACH` is the
only teardown point guaranteed to run however your addon goes away — a normal
unload, a force-unload, or a Lua error during unload — and it runs before your
image is unmapped. Do not replace it with an unload event handler. The `false`
argument means "do not wait": the loader lock is held there, so only lock-free
stores are performed.

## Two obligations

**Leave device state as you found it.** Several addons draw back to back in one
frame. If you change a render state and do not restore it, whoever draws next
inherits it. An `IDirect3DStateBlock8` — `CreateStateBlock(D3DSBT_ALL)` once,
`Capture()` before, `Apply()` after — is the clean way to stay independent.

**Keep the stack aligned.** `SCENEHOOK_ALIGN_STACK` matters on GCC/MinGW builds:
FFXi's render thread does not guarantee a 16-byte aligned stack and SSE spills
will fault without it. It expands to nothing on MSVC.

## How it works

`draw_scene` is patched exactly once with an indirect jump:

```
draw_scene:   FF 25 <&owner_ptr>   90 90 90        (6 + 3 = 9 bytes)
```

`owner_ptr` and the trampoline holding the displaced prologue live in a single
`VirtualAlloc` block that belongs to no module and is never freed, so the patch
does not depend on any DLL staying mapped.

```
owner_ptr == trampoline        nobody is drawing; draw_scene behaves
                               exactly as it always did
owner_ptr == a module's stub   that module drives the frame: it calls the
                               trampoline, then every registered callback
```

Handing the frame between modules is a single 4-byte aligned pointer store,
which is atomic on x86. When the module that installed the patch unloads, its
`DllMain` stores a surviving client's stub into `owner_ptr` — or the trampoline
if it was the last one out — before its image unmaps. Nothing is ever
unpatched, so unload order cannot matter.

Modules find each other through a named file mapping keyed on process ID. Its
handle and view are leaked deliberately: both belong to the process rather than
to any module, which is what lets the hook outlive every participant and still
be there when one comes back. Total cost is one page and a handle for the life
of the client.

## Limits

Sixty-four clients, first come first served.

An addon that patches `draw_scene` itself, without using SceneHook, will still
conflict. The failure mode is a message rather than a crash: whichever side
loses reports `draw_scene signature not found` and draws nothing.

Every participant must build against a byte-identical copy of `SceneHook.h`. The
ABI version is checked at runtime, and a module that meets a bus built from a
different version refuses to join rather than guess at the layout. `ready`,
`abi_version` and `size` sit at fixed offsets and never move; anything else may
only be appended to.

32-bit only, which a `static_assert` enforces.

## v2.2 (2026-12-13)

**Compatible with v2.0 and v2.1 copies.** The bus layout and
`SCENEHOOK_ABI_VERSION` (2) are unchanged.

What changed:

- A frame can still be inside a module's stub when the second that
  `scenehook_unregister(..., true)` waits has passed: when the unload itself is
  what the render thread is waiting for, the frame cannot finish until the
  unload returns. The module then unmapped and the frame returned into code
  that was gone. Now, when the wait runs out with a frame still inside, the
  module takes one more reference on its own image and lets it go from a thread
  of its own once the frame has left. Nothing is pinned for good, and a reload
  in between shares the image.
- Nothing to change in your module: the call is the same.

## v2.1 (2026-10-30)

**Compatible with v2.0 copies.** The bus layout, the client table and
`SCENEHOOK_ABI_VERSION` (2) are unchanged, so a module built with v2.1 and one
built with v2.0 attach to the same bus, draw in the same frame and hand the
frame to each other exactly as before, in any load or unload order. Nothing
needs updating at the same time; each module gets the v2.1 protection for
itself when it is rebuilt with these two files.

What changed:

- `in_flight` now covers the owner stub's call into the game's own `draw_scene`
  as well as the clients' callbacks, and `scenehook_unregister(..., true)` waits
  up to a second for it. Before, a module unloaded while the render thread was
  inside `draw_scene` could return into that module's stub after it had
  unmapped. A v2.0 stub alongside simply counts a shorter span.
- `find_draw_scene` refuses a build where the prologue matches more than once.
- Call `scenehook_unregister(bus, slot, true)` from your module's own shutdown
  (the function your Lua calls on `unload`), not only from `DllMain`: the wait
  can only happen there. Keep the `DllMain` call with `may_wait = false` as the
  backstop.
