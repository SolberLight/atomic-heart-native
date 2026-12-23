"""Prepare the pinned zlib-licensed DXVK 2.7.1 (d3d11 + dxgi) for ARM64 Android and a headless
Linux host. Used by the EXP build (tools/build.sh with DXVK_MAJOR=2).

  prepare.py <dxvk 2.7.1 source with submodules> <output dir>

DXVK 2.x builds natively and on ARM64 without help; what this script adds is the port's side:
the window system (gfx/dxvk2/hp_wsi.cpp instead of SDL/GLFW), the Vulkan driver choice
(hp_vk_gipa), Win32 waitable objects through the recompiled runtime, Android surface handling,
pipeline compile hooks + a persistent VkPipelineCache (hp_pipe.cpp) and logging to logcat.
Every patch asserts its anchor text, so a different DXVK revision fails loudly.
It also writes sources.cmake (the meson source lists) and the generated headers DXVK expects.
"""
import argparse, hashlib, pathlib, re, shutil
# prepare.py and the files it copies: the digest tools/build.sh and gfx/dxvk2/CMakeLists.txt check
DIGEST_FILES = ("prepare.py", "hp_pipe.h", "hp_pipe.cpp", "hp_upscale.h", "hp_upscale.cpp",
                "upscale/hp_fsr_easu.frag", "upscale/hp_fsr_rcas.frag")

VERSION = "2.7.1"
ap = argparse.ArgumentParser()
ap.add_argument("source", type=pathlib.Path)
ap.add_argument("output", type=pathlib.Path)
args = ap.parse_args()
src, out = args.source, args.output
if f"version : '{VERSION}'" not in (src / "meson.build").read_text():
    raise SystemExit(f"Unexpected DXVK source (want {VERSION}): {src}")
for sub in ("include/vulkan/include/vulkan/vulkan.h", "include/spirv/include/spirv/unified1/spirv.hpp",
            "include/native/directx/d3d11.h"):
    if not (src / sub).is_file():
        raise SystemExit(f"DXVK submodule missing: {sub}")
if out.exists():
    shutil.rmtree(out)
out.mkdir(parents=True)
shutil.copytree(src / "src", out / "src")
shutil.copytree(src / "include/native", out / "include/native")
shutil.copytree(src / "include/vulkan/include", out / "include/vulkan/include")
shutil.copytree(src / "include/spirv/include", out / "include/spirv/include")
shutil.copy2(src / "LICENSE", out / "LICENSE")
here = pathlib.Path(__file__).parent
for f in ("hp_pipe.h", "hp_pipe.cpp", "hp_upscale.h", "hp_upscale.cpp"):
    shutil.copy2(here / f, out / "src/dxvk" / f)

# ---- upscalers of the present path (hp_upscale.cpp): FSR 1 (MIT) and Snapdragon GSR 1 (BSD-3-Clause), fetched
# by tools/fetch_deps.sh into third_party/upscalers. The FSR passes are small wrappers around AMD's headers
# (gfx/dxvk2/upscale); Snapdragon GSR 1 is one fragment shader, given DXVK's binding layout below.
UP = here.parent.parent / "third_party/upscalers"
SH = out / "src/dxvk/shaders"
for f in ("hp_fsr_easu.frag", "hp_fsr_rcas.frag"):
    shutil.copy2(here / "upscale" / f, SH / f)
for f in ("ffx_a.h", "ffx_fsr1.h"):
    shutil.copy2(UP / "fsr1" / f, SH / f)
sgsr = (UP / "sgsr1/sgsr1_shader_mobile.frag").read_text()
def sub(old, new, text, regex=False):
    n = len(re.findall(old, text, re.S)) if regex else text.count(old)
    if n < 1:
        raise SystemExit(f"Snapdragon GSR patch mismatch: {old[:60]!r}")
    return re.sub(old, new, text, flags=re.S) if regex else text.replace(old, new)
sgsr = sub("#version 300 es", "#version 450\n#extension GL_EXT_nonuniform_qualifier : require", sgsr)
sgsr = sub(r"#if defined\(UseUniformBlock\).*?#endif\n",
    "layout(set = 0, binding = 0) uniform sampler s_samplers[];\n"
    "layout(set = 1, binding = 0) uniform texture2D s_src;\n"
    "layout(push_constant) uniform push_block {\n"
    "  highp vec4 ViewportInfo[1];   // 1/size, size of the source\n"
    "  uvec4 p_pad0, p_pad1, p_pad2;\n"
    "  uint p_sampler;\n"
    "  float p_sharpness;\n"
    "};\n"
    "#define ps0 sampler2D(s_src, s_samplers[p_sampler])\n", sgsr, regex=True)
sgsr = sub("#define EdgeSharpness 2.0", "#define EdgeSharpness p_sharpness", sgsr)
sgsr = sub("layout(location=0) in highp vec4 in_TEXCOORD0;",
    "layout(location=0) in highp vec2 hp_coord;   // dxvk_present_vert\n#define in_TEXCOORD0 vec4(hp_coord, 0.0, 0.0)", sgsr)
sgsr = sub("int mode = OperationMode;", "const int mode = OperationMode;", sgsr)
sgsr = sub(r"highp vec2\(", "vec2(", sgsr, regex=True)
(SH / "hp_sgsr1.frag").write_text(sgsr)


def replace(path, old, new, count=1):
    f = out / path
    t = f.read_text()
    n = t.count(old)
    if n < 1 or (count and n < count):
        raise SystemExit(f"Patch mismatch: {path}: {old[:70]!r}")
    if count == 1:
        t = t.replace(old, new, 1)
    elif count == 0:
        t = t.replace(old, new)
    else:
        if n != count:
            raise SystemExit(f"Patch count mismatch ({n} != {count}): {path}: {old[:70]!r}")
        t = t.replace(old, new)
    f.write_text(t)


# ---- source lists from meson -------------------------------------------------------------------
def meson_list(path, var):
    t = (src / path).read_text()
    m = re.search(r"^%s\s*=\s*(?:files\()?\[(.*?)\]" % re.escape(var), t, re.S | re.M)
    if not m:
        raise SystemExit(f"meson list {var} not found in {path}")
    base = pathlib.PurePosixPath(path).parent
    return [str(base / f) for f in re.findall(r"'([^']+)'", m.group(1))]


def norm(p):
    parts = []
    for x in pathlib.PurePosixPath(p).parts:
        if x == "..":
            parts.pop()
        else:
            parts.append(x)
    return "/".join(parts)


sources = []
for path, var in (("src/util/meson.build", "util_src"), ("src/spirv/meson.build", "spirv_src"),
                  ("src/vulkan/meson.build", "vkcommon_src"), ("src/dxvk/meson.build", "dxvk_src"),
                  ("src/dxbc/meson.build", "dxbc_src"), ("src/dxgi/meson.build", "dxgi_src"),
                  ("src/d3d11/meson.build", "d3d11_src"), ("src/d3d11/meson.build", "d3d10_src"),
                  ("src/d3d11/meson.build", "dxgi_common_src")):
    for s in meson_list(path, var):
        s = norm(s)
        if s not in sources:
            sources.append(s)
sources += ["src/wsi/wsi_platform.cpp", "src/dxvk/hp_pipe.cpp", "src/dxvk/hp_upscale.cpp"]   # the HP driver: gfx/dxvk2/hp_wsi.cpp
shaders = [norm(s) for s in meson_list("src/dxvk/meson.build", "dxvk_shaders") + meson_list("src/d3d11/meson.build", "d3d11_shaders")]
shaders += ["src/dxvk/shaders/hp_fsr_easu.frag", "src/dxvk/shaders/hp_fsr_rcas.frag", "src/dxvk/shaders/hp_sgsr1.frag"]
for s in sources + shaders:
    if not (out / s).is_file():
        raise SystemExit("listed source missing: " + s)
(out / "sources.cmake").write_text("set(HP_DXVK_SOURCES\n" + "".join(f"  ${{DXVK_SOURCE}}/{s}\n" for s in sources) + ")\n")
(out / "shaders.txt").write_text("".join(s + "\n" for s in shaders))

# ---- generated headers (meson's vcs_tag / configure_file) ---------------------------------------
gen = out / "generated"
gen.mkdir()
(gen / "version.h").write_text(f'#pragma once\n\n#define DXVK_VERSION "v{VERSION}-hp-android"\n')
(gen / "buildenv.h").write_text('#pragma once\n\n#define DXVK_TARGET "aarch64"\n#define DXVK_COMPILER "clang"\n#define DXVK_COMPILER_VERSION "ndk"\n')

# ---- logging: every line also through the port's hook (logcat / runtime log) --------------------
replace("src/util/log/log.cpp", '#include "log.h"\n',
        '#include "log.h"\nextern "C" __attribute__((weak)) void hp_dxvk_log(int level, const char* line);\n')
replace("src/util/log/log.cpp", "          std::cerr << adjusted;\n",
        "          std::cerr << adjusted;\n          if (hp_dxvk_log) hp_dxvk_log(int(level), line.c_str());\n")

# ---- d3d11 and dxgi live in one library here: one logger instance -------------------------------
replace("src/dxgi/dxgi_main.cpp", '  Logger Logger::s_instance("dxgi.log");\n', '  // logger instance: see d3d11_main.cpp (single library)\n')

# ---- Vulkan entry point: system loader, or a user-supplied driver (adrenotools) -----------------
# hp_vk_gipa() (gfx/hp_d3d11.cpp) returns the system vkGetInstanceProcAddr unless the launcher chose
# a custom Vulkan driver.
replace("src/vulkan/vulkan_loader.cpp", "namespace dxvk::vk {\n",
        'extern "C" PFN_vkGetInstanceProcAddr hp_vk_gipa(void);\n\nnamespace dxvk::vk {\n')
replace("src/vulkan/vulkan_loader.cpp",
        "  LibraryLoader::LibraryLoader() {\n    std::tie(m_library, m_getInstanceProcAddr) = loadVulkanLibrary();\n  }",
        "  LibraryLoader::LibraryLoader() {\n    (void)&loadVulkanLibrary;\n    m_getInstanceProcAddr = hp_vk_gipa();\n  }")

# ---- window system: the port's own driver (gfx/dxvk2/hp_wsi.cpp), the default here ---------------
WP = "src/wsi/wsi_platform.cpp"
replace(WP, "  static const WsiBootstrap *wsiBootstrap[] = {\n",
        "#if defined(DXVK_WSI_HP)\n  extern WsiBootstrap HpWSI;\n#endif\n\n"
        "  static const WsiBootstrap *wsiBootstrap[] = {\n#if defined(DXVK_WSI_HP)\n    &HpWSI,\n#endif\n")
replace(WP, '#if defined(DXVK_WSI_WIN32)\n        hint = "Win32";\n#else',
        '#if defined(DXVK_WSI_HP)\n        hint = "HP";\n#elif defined(DXVK_WSI_WIN32)\n        hint = "Win32";\n#else')

# ---- Win32 waitable objects through the recompiled runtime --------------------------------------
# DXVK native has no Win32 semaphores/events: the frame latency waitable object, Flush1 and
# ID3D11Fence::SetEventOnCompletion would do nothing. The runtime provides them as guest handles
# (runtime/src/native_call.c, hp_dxvk_* hooks), which the guest can wait on.
WC = "src/util/util_win32_compat.h"
replace(WC, '#include "log/log.h"\n',
        '#include "log/log.h"\n\n'
        'extern "C" void* hp_dxvk_sem_create(uint32_t initial, uint32_t max);\n'
        'extern "C" void hp_dxvk_sem_release(void* h);\n'
        'extern "C" void hp_dxvk_event_set(void* h);\n'
        'extern "C" void hp_dxvk_handle_close(void* h);\n')
replace(WC, '  dxvk::Logger::warn("CreateSemaphoreA not implemented.");\n  return nullptr;',
        '  return hp_dxvk_sem_create(uint32_t(lInitialCount), uint32_t(lMaximumCount));')
replace(WC, '  dxvk::Logger::warn("ReleaseSemaphore not implemented.");\n  return FALSE;',
        '  if (!hSemaphore) return FALSE;\n  for (LONG i = 0; i < lReleaseCount; i++)\n    hp_dxvk_sem_release(hSemaphore);\n  return TRUE;')
replace(WC, '  dxvk::Logger::warn("SetEvent not implemented.");\n  return FALSE;',
        '  if (!hEvent) return FALSE;\n  hp_dxvk_event_set(hEvent);\n  return TRUE;')
replace(WC, '  dxvk::Logger::warn("DuplicateHandle not implemented.");\n  return FALSE;',
        '  // the guest gets the swap chain\'s own handle (the runtime has no handle duplication here)\n'
        '  if (!lpTargetHandle || !hSourceHandle) return FALSE;\n  *lpTargetHandle = hSourceHandle;\n  return TRUE;')
replace(WC, '  dxvk::Logger::warn("CloseHandle not implemented.");\n  return FALSE;',
        '  if (!hObject) return FALSE;\n  hp_dxvk_handle_close(hObject);\n  return TRUE;')
replace(WC, '  dxvk::Logger::warn("GetCurrentProcess not implemented.");\n  return nullptr;',
        '  return reinterpret_cast<HANDLE>(intptr_t(-1));')
# DuplicateHandle hands out the swap chain's handle itself, so the swap chain must not close it
# while the guest may still wait on it: it is left open (one per swap chain).
replace("src/d3d11/d3d11_swapchain.cpp", "  void D3D11SwapChain::DestroyFrameLatencyEvent() {\n    CloseHandle(m_frameLatencyEvent);\n  }",
        "  void D3D11SwapChain::DestroyFrameLatencyEvent() {\n    // hp: shared with the guest (DuplicateHandle), left open\n  }")

# ---- Android: VK_SUBOPTIMAL_KHR is not a reason to recreate the swap chain -----------------------
# The swap chain uses preTransform IDENTITY; Android reports SUBOPTIMAL for every image when the
# display's transform differs, and DXVK 2.x would then recreate the swap chain every frame.
PR = "src/dxvk/dxvk_presenter.cpp"
replace(PR, "namespace dxvk {\n",
        'extern "C" __attribute__((weak)) uint64_t hp_wsi_surface_gen(void);\n\n'
        "namespace dxvk {\n\n"
        "  static inline VkResult hpPresentStatus(VkResult vr) {\n"
        "#ifdef __ANDROID__\n"
        "    return vr == VK_SUBOPTIMAL_KHR ? VK_SUCCESS : vr;\n"
        "#else\n"
        "    return vr;\n"
        "#endif\n"
        "  }\n", 1)
replace(PR, "      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),\n        m_swapchain, std::numeric_limits<uint64_t>::max(),\n        sync.acquire, VK_NULL_HANDLE, &m_imageIndex);\n",
        "      m_acquireStatus = hpPresentStatus(m_vkd->vkAcquireNextImageKHR(m_vkd->device(),\n        m_swapchain, std::numeric_limits<uint64_t>::max(),\n        sync.acquire, VK_NULL_HANDLE, &m_imageIndex));\n", count=2)
replace(PR, "      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),\n        m_swapchain, std::numeric_limits<uint64_t>::max(),\n        nextSync.acquire, VK_NULL_HANDLE, &m_imageIndex);\n",
        "      m_acquireStatus = hpPresentStatus(m_vkd->vkAcquireNextImageKHR(m_vkd->device(),\n        m_swapchain, std::numeric_limits<uint64_t>::max(),\n        nextSync.acquire, VK_NULL_HANDLE, &m_imageIndex));\n")
replace(PR, "    VkResult status = m_vkd->vkQueuePresentKHR(\n      m_device->queues().graphics.queueHandle, &info);\n",
        "    VkResult status = hpPresentStatus(m_vkd->vkQueuePresentKHR(\n      m_device->queues().graphics.queueHandle, &info));\n")

# ---- Android background/resume: a new VkSurfaceKHR for a new ANativeWindow ----------------------
# Leaving the app destroys the ANativeWindow and returning provides a new one; Adreno drivers do not
# reliably report SURFACE_LOST for the old surface. hp_wsi_surface_gen() changes with the window.
PH = "src/dxvk/dxvk_presenter.h"
replace(PH, "    bool                        m_dirtySurface = false;\n",
        "    bool                        m_dirtySurface = false;\n    uint64_t                    m_hpSurfaceGen = 0;\n")
replace(PR, "    // Ensure that the swap chain gets recreated if it is dirty\n    bool hasSwapchain = m_swapchain != VK_NULL_HANDLE;\n",
        "    // hp: the platform window changed (Android pause/resume): new surface\n"
        "    if (hp_wsi_surface_gen && m_surface && m_hpSurfaceGen != hp_wsi_surface_gen())\n"
        "      m_dirtySurface = true;\n\n"
        "    // Ensure that the swap chain gets recreated if it is dirty\n    bool hasSwapchain = m_swapchain != VK_NULL_HANDLE;\n")
replace(PR, "  VkResult Presenter::createSurface() {\n    VkResult vr = m_surfaceProc(&m_surface);\n",
        "  VkResult Presenter::createSurface() {\n"
        "    if (hp_wsi_surface_gen)\n      m_hpSurfaceGen = hp_wsi_surface_gen();\n\n"
        "    VkResult vr = m_surfaceProc(&m_surface);\n")
# a window that is still held by the old swap chain or gone: drop the surface, retry next frame
replace(PR, "      vr = createSwapChain();\n\n      if (vr == VK_ERROR_SURFACE_LOST_KHR)\n        destroySurface();\n",
        "      vr = createSwapChain();\n\n      if (vr == VK_ERROR_SURFACE_LOST_KHR || vr == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR)\n        destroySurface();\n")
replace(PR, "    if (vr == VK_ERROR_SURFACE_LOST_KHR || vr == VK_ERROR_OUT_OF_DATE_KHR)\n      return VK_NOT_READY;\n",
        "    if (vr == VK_ERROR_SURFACE_LOST_KHR || vr == VK_ERROR_OUT_OF_DATE_KHR || vr == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR)\n      return VK_NOT_READY;\n")
replace(PR, "  void Presenter::destroySurface() {\n    m_vki->vkDestroySurfaceKHR(m_vki->instance(), m_surface, nullptr);\n",
        "  void Presenter::destroySurface() {\n    if (m_surface)\n      m_vki->vkDestroySurfaceKHR(m_vki->instance(), m_surface, nullptr);\n")

# ---- Android SurfaceFlinger: opaque alpha on present ---------------------------------------------
# The engine's tonemapper writes alpha 0 into the back buffer and the UI alpha 1; SurfaceFlinger
# blends the SurfaceView's alpha over the black window, so the 3D scene would be invisible.
for sh in ("dxvk_present_frag.frag", "dxvk_present_frag_blit.frag", "dxvk_present_frag_ms.frag", "dxvk_present_frag_ms_blit.frag"):
    replace("src/dxvk/shaders/" + sh, "  o_color = sc_rgb_to_output(o_color);\n",
            "  o_color = sc_rgb_to_output(o_color);\n  o_color.a = 1.0f;\n")

# ---- present path: upscaling a smaller back buffer to the output size (hp_upscale.h) -------------
BH = "src/dxvk/dxvk_swapchain_blitter.h"
replace(BH, '#include "../dxvk/dxvk_context.h"\n', '#include "../dxvk/dxvk_context.h"\n#include "../dxvk/hp_upscale.h"\n')
replace(BH, "  private:\n\n", "  private:\n\n    hp::Upscaler m_hpUpscaler;\n\n")
BC = "src/dxvk/dxvk_swapchain_blitter.cpp"
replace(BC, """    if (m_gammaBuffer)
      uploadGammaImage(ctx);
""", """    // hp: FSR 1 / Snapdragon GSR 1 upscale to the output size first (HP_UPSCALER, hp_upscale.cpp)
    Rc<DxvkImageView> hpSrcView = srcView;
    m_hpUpscaler.run(m_device, ctx, hpSrcView, srcRect, dstRect);

    if (m_gammaBuffer)
      uploadGammaImage(ctx);
""")
replace(BC, """    performDraw(ctx, dstView, dstRect,
      srcView, srcRect, composite);""", """    performDraw(ctx, dstView, dstRect,
      hpSrcView, srcRect, composite);""")

# ---- pipeline compiles: hooks + persistent VkPipelineCache (hp_pipe.h) ---------------------------
GP = "src/dxvk/dxvk_graphics.cpp"
SH = "src/dxvk/dxvk_shader.cpp"
CP = "src/dxvk/dxvk_compute.cpp"
for f in (GP, SH, CP):
    replace(f, '#include "dxvk_device.h"\n', '#include "dxvk_device.h"\n#include "hp_pipe.h"\n')
# vertex input / fragment output libraries: small fixed-function parts, kind 3
replace(GP, "    VkResult vr = vk->vkCreateGraphicsPipelines(vk->device(),\n      VK_NULL_HANDLE, 1, &info, nullptr, &m_pipeline);\n",
        "    VkResult vr = hp::createGraphics(vk, 3, &info, &m_pipeline);\n", count=2)
ONE = "    VkResult vr = vk->vkCreateGraphicsPipelines(vk->device(), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);\n"
# first in the file: createBasePipeline (fast link of libraries), second: createOptimizedPipeline
replace(GP, ONE, "    VkResult vr = hp::createGraphics(vk, 3, &info, &pipeline, false);\n")
replace(GP, ONE, "    VkResult vr = hp::createGraphics(vk, 0, &info, &pipeline);\n")
# shader libraries (vertex, fragment)
replace(SH, ONE, "    VkResult vr = hp::createGraphics(vk, 0, &info, &pipeline);\n", count=2)
replace(SH, "    VkResult vr = vk->vkCreateComputePipelines(vk->device(), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);\n",
        "    VkResult vr = hp::createCompute(vk, &info, &pipeline);\n")
replace(CP, "    VkResult vr = vk->vkCreateComputePipelines(vk->device(),\n          VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);\n",
        "    VkResult vr = hp::createCompute(vk, &info, &pipeline);\n")
for f in (GP, SH, CP):
    t = (out / f).read_text()
    if "vkCreateGraphicsPipelines" in t or "vkCreateComputePipelines" in t:
        raise SystemExit("unhooked pipeline creation left in " + f)
# the cache is saved and destroyed with the device
replace("src/dxvk/dxvk_device.cpp", '#include "dxvk_device.h"\n', '#include "dxvk_device.h"\n#include "hp_pipe.h"\n')
replace("src/dxvk/dxvk_device.cpp", "    m_objects.pipelineManager().stopWorkerThreads();\n  }",
        "    m_objects.pipelineManager().stopWorkerThreads();\n\n    hp::releasePipelineCache(m_vkd.ptr());\n  }")

# ---- compiler workers on Android ------------------------------------------------------------------
# DXVK starts one worker per core (8 here) at SCHED_IDLE. With the game, the JIT and its precompiler
# using the CPU, SCHED_IDLE workers could wait for seconds while the render thread waits for a
# shader library they hold. Android: 6 workers (HP_DXVK_COMPILER_THREADS or dxvk.numCompilerThreads
# override) at nice 4; the low-priority ones (optimized pipelines, nothing waits for them) at nice 15
# and on the little cores (runtime/src/core.c placer: "dxvk-shader-l").
# Adapter selection: log the devices found and why one is rejected at warn level (what the port forwards
# by default), so runtime.log names a missing feature (maintenance5, pipeline libraries...) and the
# launcher can explain a start-up failure.
DF = "src/dxvk/dxvk_device_filter.cpp"
replace(DF, '    Logger::info(str::format("Found device: ",', '    Logger::warn(str::format("Found device: ",')
replace(DF, '      Logger::info(str::format("  Skipping: ", compatError));', '      Logger::warn(str::format("  Skipping: ", compatError));')

PM = "src/dxvk/dxvk_pipemanager.cpp"
replace(PM, '#include "dxvk_pipemanager.h"\n',
        '#include "dxvk_pipemanager.h"\n#include "hp_pipe.h"\n\n#include <cstdlib>\n#include <sys/resource.h>\n#include <version.h>\n')
replace(PM, "      if (m_device->config().numCompilerThreads > 0)\n        workerCount = m_device->config().numCompilerThreads;\n",
        "#ifdef __ANDROID__\n"
        "      workerCount = std::min(workerCount, 6u);\n"
        "      if (const char* hpThreads = std::getenv(\"HP_DXVK_COMPILER_THREADS\"))\n"
        "        if (std::atoi(hpThreads) > 0) workerCount = uint32_t(std::atoi(hpThreads));\n"
        "#endif\n"
        "      if (m_device->config().numCompilerThreads > 0)\n        workerCount = m_device->config().numCompilerThreads;\n")
replace(PM, "        worker.set_priority(ThreadPriority::Lowest);\n",
        "#ifndef __ANDROID__\n        worker.set_priority(ThreadPriority::Lowest);\n#endif\n")
replace(PM, '      Logger::info(str::format("DXVK: Using ", workerCount, " compiler threads"));\n',
        '      Logger::warn(str::format("hp: DXVK ", DXVK_VERSION, ": ", workerCount, " compiler threads, graphics pipeline library ",\n'
        '        m_device->canUseGraphicsPipelineLibrary() ? "on" : "off"));\n')
replace(PM, '    env::setThreadName(str::format("dxvk-shader-", suffixes.at(maxPriorityIndex)));\n',
        '    env::setThreadName(str::format("dxvk-shader-", suffixes.at(maxPriorityIndex)));\n'
        '    hp::t_worker = true;\n'
        '#ifdef __ANDROID__\n'
        '    setpriority(PRIO_PROCESS, 0, maxPriority == DxvkPipelinePriority::Low ? 15 : 4);\n'
        '#endif\n')
replace(PM, '    Logger::info(str::format("DXVK: Graphics pipeline libraries ",\n',
        '    Logger::warn(str::format("hp: DXVK ", DXVK_VERSION, ", graphics pipeline libraries ",\n')

(out / "PINNED_REVISION").write_text("v" + VERSION + "\n")
# the same digest as tools/build.sh and gfx/dxvk2/CMakeLists.txt: prepare.py + the files it copies
(out / "PREPARE_SHA256").write_text(hashlib.sha256(b"".join((here / f).read_bytes() for f in DIGEST_FILES)).hexdigest() + "\n")
print(f"Prepared DXVK {VERSION}: {len(sources)} sources, {len(shaders)} shaders -> {out}")
