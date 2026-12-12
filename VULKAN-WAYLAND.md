# Wayland Vulkan runner

Build the runner with `SONY_RENDERER=vulkan ./build-wayland.sh` after
providing the matching release engine at `build/libflutter_engine.so`.
The dual-renderer runner is placed in `build/vulkan-runner/` and is the
normal `./build-wayland.sh` build. `SONY_RENDERER=gles3 ./build-wayland.sh`
retains the GLES3-only development build in `build/`.
The standalone `build-vulkan-probe.sh` is a separate development tool,
not part of the production runner.

At runtime the dual runner defaults to `RENDERER=auto`: try Vulkan,
then construct a fresh GLES3 controller on Vulkan initialization failure.
Use `RENDERER=vulkan` or `RENDERER=gles3` to force one backend.
A forced Vulkan failure exits nonzero rather than falling back. No renderer
switching occurs after startup. The Vulkan loader is opened only when Vulkan
is selected; a missing loader or required entry point permits GLES3 fallback.

## Runtime policy

The Vulkan runner needs no environment overrides. It uses the deadline
platform loop, eventfd vsync wakeups, sampled stable prediction with a
48% refresh-relative phase, FIFO presentation and semaphore acquisition.
When supported, `VK_KHR_present_id2` and `VK_KHR_present_wait2` provide a
soft two-presentation budget, scoped to each swapchain. Waits are bounded
by 96% of the refresh interval (at most 32 ms); a timeout falls through to
ordinary acquisition. A wait timeout is not a reason to discard a frame.
Without the optional extensions, normal FIFO acquisition/presentation
remains available. Swapchain retirement and fence reuse retain their
existing capability-dependent behavior.

Presentation timing is observational only. The abandoned absolute-target
experiment has been removed; diagnostic timing requests cannot schedule
presentation targets. GLES3 runtime defaults are unchanged.

## Development controls

Set overrides before starting the process; unset them for normal use.

Set `SONY_RENDERER_VERBOSE=1` to report GPU capabilities, renderer
configuration, swapchain creation and event-loop details without enabling
frame timing instrumentation. The standalone Vulkan development probe
remains verbose by default. Errors and automatic fallback warnings are
always reported.

| Variable | Vulkan default | Other supported values |
| --- | --- | --- |
| `SONY_EVENT_LOOP` | `deadline` | `poll` |
| `SONY_VSYNC_WAKEUP` | `1` | `0` |
| `SONY_VSYNC_PREDICTION` | `stable` | `stable-hold`, `legacy` (`stable-sampled` aliases `stable`) |
| `SONY_VSYNC_PHASE_US` | `auto` | integer microseconds, 0–6000 |
| `SONY_VULKAN_PRESENT_MODE` | `fifo` | `mailbox`, `auto` (prefer mailbox) |
| `SONY_VULKAN_ACQUIRE` | `semaphore` | `fence` |
| `SONY_VULKAN_PRESENT_BUDGET` | `2` (if supported) | `0` |
| `SONY_VULKAN_PRESENT_TIMEOUT` | `relative` | `fixed` (8 ms control) |
| `SONY_VULKAN_PRESENT_FENCES` | enabled if supported | `0` |
| `SONY_VULKAN_RECLAIM` | enabled if supported | `0` |
| `SONY_VULKAN_PRESENT_FENCE_REUSE` | `1` | `0` |

For native frame/wait tracing, set `SONY_VULKAN_TRACE` to a CSV path.
To add presentation-stage timestamps, also set `SONY_VULKAN_CORRELATION=1`
and `SONY_VULKAN_PRESENT_TIMING=1`. GPU timestamp queries are independently
opt-in with `SONY_VULKAN_GPU_TIMING=1`. Validation layers and textual
wall-clock timing are separate opt-in controls (`SONY_VULKAN_VALIDATION=1`,
`SONY_VULKAN_TIMING=1` or `all`). `SONY_VULKAN_GPU` optionally filters the
physical device. Diagnostics are off by default and may affect scheduling.
A presentation timestamp is a driver report, not an independent physical
scanout measurement.
