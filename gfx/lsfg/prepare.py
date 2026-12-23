#!/usr/bin/env python3
"""Prepare lsfg-vk 1.0.0 (MIT) for the port's frame generation (liblsfg.so).

    prepare.py <third_party/lsfg-vk-1.0.0> <out dir>

Copies the frame generation backend (framegen/), the Vulkan layer (src/, include/), pe-parse and volk
into <out dir> and patches them for Android:

- Shared semaphores travel as sync fds. Turnip on KGSL exports binary semaphores only as SYNC_FD (no
  OPAQUE_FD), and a sync fd is a one-shot copy of a pending signal. The layer already creates fresh
  semaphores every frame and hands their fds to the backend, so the change is local: export each fd
  right after the submit that signals it, import it as a temporary payload, and let the backend
  return the fds of the semaphores it signals (presentContext's outSem becomes an output).
- The backend's own Vulkan instance loads through the driver the port selected (volkInitializeCustom
  with hp_lsfg_next_gipa) instead of the system libvulkan.
- The swapchain's present-mode list (VK_EXT_swapchain_maintenance1) is narrowed to the mode the layer
  enforces, so DXVK's present-time mode switch stays valid.
- Configuration and DXBC translation come from the port (hp_lsfg.cpp): no toml file, no exe matching,
  and DXVK 2.7.1's DXBC compiler instead of the dxbc submodule, whose repository no longer exists.

Images are still shared as OPAQUE_FD memory, which Turnip exports and imports.
"""
import hashlib
import shutil
import sys
from pathlib import Path

src = Path(sys.argv[1]).resolve()
out = Path(sys.argv[2]).resolve()
here = Path(__file__).resolve().parent

if not (src / "framegen/public/lsfg_3_1.hpp").is_file():
    raise SystemExit(f"not an lsfg-vk 1.0.0 tree: {src}")

if out.exists():
    shutil.rmtree(out)
out.mkdir(parents=True)


def copy(rel, dst=None):
    s, d = src / rel, out / (dst or rel)
    if s.is_dir():
        shutil.copytree(s, d)
    else:
        d.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(s, d)


for rel in ("LICENSE.md", "PINNED_REVISION", "include",
            "framegen/LICENSE.md", "framegen/include", "framegen/public",
            "framegen/src/common", "framegen/src/core", "framegen/src/pool",
            "framegen/v3.1_include", "framegen/v3.1_src", "framegen/v3.1p_include", "framegen/v3.1p_src",
            "src/context.cpp", "src/hooks.cpp", "src/layer.cpp", "src/extract/extract.cpp",
            "src/mini", "src/utils/utils.cpp",
            "thirdparty/pe-parse/LICENSE", "thirdparty/pe-parse/pe-parser-library/include",
            "thirdparty/pe-parse/pe-parser-library/src/buffer.cpp",
            "thirdparty/pe-parse/pe-parser-library/src/parse.cpp",
            "thirdparty/pe-parse/pe-parser-library/src/unicode_codecvt.cpp",
            "thirdparty/volk/LICENSE.md", "thirdparty/volk/volk.c", "thirdparty/volk/volk.h"):
    copy(rel)


def replace(path, old, new, count=1):
    f = out / path
    t = f.read_text()
    n = t.count(old)
    if n != count:
        raise SystemExit(f"Patch mismatch ({n} != {count}): {path}: {old[:70]!r}")
    f.write_text(t.replace(old, new))


# ---- framegen: own instance through the port's driver ------------------------------------------
replace("framegen/src/core/instance.cpp", "using namespace LSFG::Core;\n",
        'using namespace LSFG::Core;\n\n'
        '// (port) the Vulkan driver the port loaded (gfx/lsfg/hp_lsfg.cpp)\n'
        'extern "C" PFN_vkGetInstanceProcAddr hp_lsfg_next_gipa(void);\n')
replace("framegen/src/core/instance.cpp", "    volkInitialize();\n",
        "    volkInitializeCustom(hp_lsfg_next_gipa());\n")

# ---- framegen: device features for the capabilities DXVK 2.7.1's shaders declare -----------------
# (PhysicalStorageBufferAddresses, RuntimeDescriptorArray, StorageImageWriteWithoutFormat)
DEV = "framegen/src/core/device.cpp"
replace(DEV, """        .timelineSemaphore = VK_TRUE,
        .vulkanMemoryModel = VK_TRUE""", """        .runtimeDescriptorArray = VK_TRUE,
        .timelineSemaphore = VK_TRUE,
        .bufferDeviceAddress = VK_TRUE,
        .vulkanMemoryModel = VK_TRUE""")
replace(DEV, """        .enabledExtensionCount = static_cast<uint32_t>(requiredExtensions.size()),
        .ppEnabledExtensionNames = requiredExtensions.data()
    };
    VkDevice deviceHandle{};""", """        .enabledExtensionCount = static_cast<uint32_t>(requiredExtensions.size()),
        .ppEnabledExtensionNames = requiredExtensions.data(),
        .pEnabledFeatures = &coreFeatures
    };
    VkDevice deviceHandle{};""")
replace(DEV, "    const VkDeviceQueueCreateInfo computeQueueDesc{", """    VkPhysicalDeviceFeatures coreFeatures{};
    coreFeatures.shaderStorageImageWriteWithoutFormat = VK_TRUE;
    const VkDeviceQueueCreateInfo computeQueueDesc{""")

# ---- framegen: sync fd semaphores --------------------------------------------------------------
replace("framegen/include/core/semaphore.hpp",
        "        Semaphore(const Core::Device& device, int fd);\n",
        "        Semaphore(const Core::Device& device, int fd);\n\n"
        "        /// (port) A binary semaphore whose pending signal can be exported as a sync fd.\n"
        "        static Semaphore makeExportable(const Core::Device& device);\n\n"
        "        /// (port) Export the submitted signal as a sync fd (-1: already signaled).\n"
        "        [[nodiscard]] int exportSyncFd(const Core::Device& device) const;\n")

SEM = "framegen/src/core/semaphore.cpp"
replace(SEM, """Semaphore::Semaphore(const Core::Device& device, int fd) {
    // create semaphore
    const VkExportSemaphoreCreateInfo exportInfo{
        .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT
    };
    const VkSemaphoreCreateInfo desc{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &exportInfo
    };""", """Semaphore::Semaphore(const Core::Device& device, int fd) {
    // (port) plain binary semaphore that receives a temporary sync fd payload
    const VkSemaphoreCreateInfo desc{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO
    };""")
replace(SEM, """        .semaphore = semaphoreHandle,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
        .fd = fd // closes the fd""", """        .semaphore = semaphoreHandle,
        .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
        .fd = fd // closes the fd (-1: already signaled)""")
replace(SEM, "void Semaphore::signal(", """Semaphore Semaphore::makeExportable(const Core::Device& device) {
    const VkExportSemaphoreCreateInfo exportInfo{
        .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT
    };
    const VkSemaphoreCreateInfo desc{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &exportInfo
    };
    VkSemaphore semaphoreHandle{};
    auto res = vkCreateSemaphore(device.handle(), &desc, nullptr, &semaphoreHandle);
    if (res != VK_SUCCESS || semaphoreHandle == VK_NULL_HANDLE)
        throw LSFG::vulkan_error(res, "Unable to create exportable semaphore");

    Semaphore s;
    s.isTimeline = false;
    s.semaphore = std::shared_ptr<VkSemaphore>(
        new VkSemaphore(semaphoreHandle),
        [dev = device.handle()](VkSemaphore* semaphoreHandle) {
            vkDestroySemaphore(dev, *semaphoreHandle, nullptr);
        }
    );
    return s;
}

int Semaphore::exportSyncFd(const Core::Device& device) const {
    auto vkGetSemaphoreFdKHR = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(
        vkGetDeviceProcAddr(device.handle(), "vkGetSemaphoreFdKHR"));
    const VkSemaphoreGetFdInfoKHR fdInfo{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
        .semaphore = this->handle(),
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT
    };
    int fd = -1;
    auto res = vkGetSemaphoreFdKHR(device.handle(), &fdInfo, &fd);
    if (res != VK_SUCCESS)
        throw LSFG::vulkan_error(res, "Unable to export semaphore as sync fd");
    return fd;
}

void Semaphore::signal(""")

# The contexts (LSFG 3.1 and its performance variant): -2 = no semaphores (benchmark), -1 is a valid
# "already signaled" sync fd; the backend returns the fds of the semaphores it signals.
for v in ("v3.1", "v3.1p"):
    inc = "v3_1" if v == "v3.1" else "v3_1p"
    replace(f"framegen/{v}_include/{inc}/context.hpp",
            "int inSem, const std::vector<int>& outSem);", "int inSem, std::vector<int>& outSem);")
    C = f"framegen/{v}_src/context.cpp"
    replace(C, "int inSem, const std::vector<int>& outSem) {", "int inSem, std::vector<int>& outSem) {")
    replace(C, "    if (inSem >= 0) data.inSemaphore = Core::Semaphore(vk.device, inSem);\n",
               "    if (inSem != -2) data.inSemaphore = Core::Semaphore(vk.device, inSem);\n")
    replace(C, "    if (inSem < 0) waits.clear();\n", "    if (inSem == -2) waits.clear();\n")
    replace(C, "        if (inSem >= 0) outSemaphore = Core::Semaphore(vk.device, outSem.empty() ? -1 : outSem.at(pass));\n",
               "        if (inSem != -2) outSemaphore = Core::Semaphore::makeExportable(vk.device);\n")
    replace(C, "        if (inSem < 0) signals.clear();\n", "        if (inSem == -2) signals.clear();\n")
    replace(C, """        buf2.submit(vk.device.getComputeQueue(), completionFence,
            { internalSemaphore }, std::nullopt,
            signals, std::nullopt);
""", """        buf2.submit(vk.device.getComputeQueue(), completionFence,
            { internalSemaphore }, std::nullopt,
            signals, std::nullopt);
        if (inSem != -2) {
            if (outSem.size() <= pass) outSem.resize(pass + 1, -1);
            outSem.at(pass) = outSemaphore.exportSyncFd(vk.device);
        }
""")
    L = f"framegen/{v}_src/lsfg.cpp"
    ns = "LSFG_3_1" if v == "v3.1" else "LSFG_3_1P"
    replace(L, f"void {ns}::presentContext(int32_t id, int inSem, const std::vector<int>& outSem) {{",
               f"void {ns}::presentContext(int32_t id, int inSem, std::vector<int>& outSem) {{")
    H = "framegen/public/lsfg_3_1.hpp" if v == "v3.1" else "framegen/public/lsfg_3_1p.hpp"
    replace(H, "void presentContext(int32_t id, int inSem, const std::vector<int>& outSem);",
               "void presentContext(int32_t id, int inSem, std::vector<int>& outSem);")

# ---- layer: sync fd semaphores -------------------------------------------------------------------
replace("include/mini/semaphore.hpp", "        Semaphore(VkDevice device, int* fd);\n",
        "        Semaphore(VkDevice device, int* fd);\n\n"
        "        /// (port) Export the submitted signal as a sync fd (-1: already signaled).\n"
        "        [[nodiscard]] int exportSyncFd(VkDevice device) const;\n\n"
        "        /// (port) Take a sync fd as a temporary payload (closes the fd).\n"
        "        void importSyncFd(VkDevice device, int fd) const;\n")
MS = "src/mini/semaphore.cpp"
replace(MS, """Semaphore::Semaphore(VkDevice device, int* fd) {
    // create semaphore
    const VkExportSemaphoreCreateInfo exportInfo{
        .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT
    };""", """Semaphore::Semaphore(VkDevice device, int* fd) {
    // (port) exportable as a sync fd once its signal is submitted (exportSyncFd); *fd stays -1 here
    const VkExportSemaphoreCreateInfo exportInfo{
        .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT
    };""")
replace(MS, """    // export semaphore to fd
    const VkSemaphoreGetFdInfoKHR fdInfo{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
        .semaphore = semaphoreHandle,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT
    };
    res = Layer::ovkGetSemaphoreFdKHR(device, &fdInfo, fd);
    if (res != VK_SUCCESS || *fd < 0)
        throw LSFG::vulkan_error(res, "Unable to export semaphore to fd");
""", "    *fd = -1;\n")
(out / MS).write_text((out / MS).read_text() + """
int Semaphore::exportSyncFd(VkDevice device) const {
    const VkSemaphoreGetFdInfoKHR fdInfo{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
        .semaphore = this->handle(),
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT
    };
    int fd = -1;
    auto res = Layer::ovkGetSemaphoreFdKHR(device, &fdInfo, &fd);
    if (res != VK_SUCCESS)
        throw LSFG::vulkan_error(res, "Unable to export semaphore as sync fd");
    return fd;
}

void Semaphore::importSyncFd(VkDevice device, int fd) const {
    const VkImportSemaphoreFdInfoKHR importInfo{
        .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
        .semaphore = this->handle(),
        .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
        .fd = fd
    };
    auto res = Layer::ovkImportSemaphoreFdKHR(device, &importInfo);
    if (res != VK_SUCCESS)
        throw LSFG::vulkan_error(res, "Unable to import sync fd into semaphore");
}
""")

# layer.cpp/hpp: vkImportSemaphoreFdKHR from the next layer (the driver)
replace("src/layer.cpp", "    PFN_vkGetSemaphoreFdKHR next_vkGetSemaphoreFdKHR{};\n",
        "    PFN_vkGetSemaphoreFdKHR next_vkGetSemaphoreFdKHR{};\n"
        "    PFN_vkImportSemaphoreFdKHR next_vkImportSemaphoreFdKHR{};\n")
replace("src/layer.cpp",
        '            success &= initDeviceFunc(*pDevice, "vkGetSemaphoreFdKHR", &next_vkGetSemaphoreFdKHR);\n',
        '            success &= initDeviceFunc(*pDevice, "vkGetSemaphoreFdKHR", &next_vkGetSemaphoreFdKHR);\n'
        '            success &= initDeviceFunc(*pDevice, "vkImportSemaphoreFdKHR", &next_vkImportSemaphoreFdKHR);\n')
replace("src/layer.cpp", """        return next_vkGetSemaphoreFdKHR(device, pGetFdInfo, pFd);
    }
""", """        return next_vkGetSemaphoreFdKHR(device, pGetFdInfo, pFd);
    }
    VkResult ovkImportSemaphoreFdKHR(
            VkDevice device,
            const VkImportSemaphoreFdInfoKHR* pImportInfo) {
        return next_vkImportSemaphoreFdKHR(device, pImportInfo);
    }
""")
hdr = (out / "include/layer.hpp").read_text()
i = hdr.index("    VkResult ovkGetSemaphoreFdKHR(")
j = hdr.index(";", i) + 1
(out / "include/layer.hpp").write_text(hdr[:j] + """
    /// (port) Call to the original vkImportSemaphoreFdKHR function.
    VkResult ovkImportSemaphoreFdKHR(
        VkDevice device,
        const VkImportSemaphoreFdInfoKHR* pImportInfo);""" + hdr[j:])

# context.cpp: export the pre-copy signal after its submit, import the backend's fds
CX = "src/context.cpp"
replace(CX, """    pass.preCopyBuf.submit(info.queue.second,
        gameRenderSemaphores2,
        { pass.preCopySemaphores.at(0).handle(),
          pass.preCopySemaphores.at(1).handle() });
""", """    pass.preCopyBuf.submit(info.queue.second,
        gameRenderSemaphores2,
        { pass.preCopySemaphores.at(0).handle(),
          pass.preCopySemaphores.at(1).handle() });
    preCopySemaphoreFd = pass.preCopySemaphores.at(0).exportSyncFd(info.device);
""")
replace(CX, """    for (size_t i = 0; i < (conf.multiplier - 1); ++i)
        pass.renderSemaphores.at(i) = Mini::Semaphore(info.device, &renderSemaphoreFds.at(i));
""", """    for (size_t i = 0; i < (conf.multiplier - 1); ++i)
        pass.renderSemaphores.at(i) = Mini::Semaphore(info.device);
""")
replace(CX, """    else
        LSFG_3_1::presentContext(*this->lsfgCtxId,
            preCopySemaphoreFd,
            renderSemaphoreFds);
""", """    else
        LSFG_3_1::presentContext(*this->lsfgCtxId,
            preCopySemaphoreFd,
            renderSemaphoreFds);
    for (size_t i = 0; i < (conf.multiplier - 1); ++i)
        pass.renderSemaphores.at(i).importSyncFd(info.device, renderSemaphoreFds.at(i));
""")

# hooks.cpp: narrow DXVK's present-mode list (swapchain_maintenance1) to the enforced mode
replace("src/hooks.cpp", """        // enforce present mode
        createInfo.presentMode = Config::activeConf.e_present;
""", """        // enforce present mode
        createInfo.presentMode = Config::activeConf.e_present;
        for (auto* s = reinterpret_cast<const VkBaseInStructure*>(createInfo.pNext); s; s = s->pNext) {
            if (s->sType != VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_EXT)
                continue;
            auto* modes = const_cast<VkSwapchainPresentModesCreateInfoEXT*>( // NOLINT
                reinterpret_cast<const VkSwapchainPresentModesCreateInfoEXT*>(s));
            if (modes->presentModeCount && modes->pPresentModes) {
                const_cast<VkPresentModeKHR*>(modes->pPresentModes)[0] = createInfo.presentMode; // NOLINT
                modes->presentModeCount = 1;
            }
        }
""")

# ---- start-up trace (HP_LSFG_TRACE=1): the steps of swapchain/context creation and the first frames ----
TR = 'extern "C" void hp_lsfg_trace(const char* fmt, ...);\n'
replace("framegen/src/pool/shaderpool.cpp", "using namespace LSFG::Pool;\n", "using namespace LSFG::Pool;\n" + TR)
replace("framegen/src/pool/shaderpool.cpp", "    auto bytecode = this->source(name);\n",
        '    hp_lsfg_trace("shader %s: translate", name.c_str());\n    auto bytecode = this->source(name);\n'
        '    hp_lsfg_trace("shader %s: %zu bytes of SPIR-V, creating module", name.c_str(), bytecode.size());\n')
replace("framegen/src/pool/shaderpool.cpp", "    Core::Pipeline pipeline(device, shader);\n",
        '    hp_lsfg_trace("pipeline %s: compile", name.c_str());\n    Core::Pipeline pipeline(device, shader);\n'
        '    hp_lsfg_trace("pipeline %s: ok", name.c_str());\n')
for v in ("v3.1", "v3.1p"):
    L = f"framegen/{v}_src/lsfg.cpp"
    replace(L, "using namespace LSFG;\n", "using namespace LSFG;\n" + TR)
    replace(L, "    instance.emplace();\n", '    hp_lsfg_trace("backend: instance");\n    instance.emplace();\n    hp_lsfg_trace("backend: device");\n')
    replace(L, "    device->shaders = Pool::ShaderPool(loader);\n",
               '    device->shaders = Pool::ShaderPool(loader);\n    hp_lsfg_trace("backend: ready");\n')
    replace(L, "    contexts.emplace(id, Context(*device, in0, in1, outN, extent, format));\n",
               '    hp_lsfg_trace("backend: context %ux%u format %d", extent.width, extent.height, (int)format);\n'
               "    contexts.emplace(id, Context(*device, in0, in1, outN, extent, format));\n"
               '    hp_lsfg_trace("backend: context ready");\n')
    C = f"framegen/{v}_src/context.cpp"
    replace(C, "using namespace LSFG_3_1", TR + "using namespace LSFG_3_1")
    replace(C, """        VK_IMAGE_ASPECT_COLOR_BIT, in1);
""", """        VK_IMAGE_ASPECT_COLOR_BIT, in1);
    hp_lsfg_trace("backend: input images imported");
""")
replace("src/hooks.cpp", "using namespace Hooks;\n", "using namespace Hooks;\n" + TR)
replace("src/hooks.cpp", "        // create swapchain\n        auto res = Layer::ovkCreateSwapchainKHR(device, &createInfo, pAllocator, pSwapchain);\n",
        '        // create swapchain\n'
        '        hp_lsfg_trace("swapchain %ux%u: %u images, present mode %d, usage %#x", createInfo.imageExtent.width,\n'
        '            createInfo.imageExtent.height, createInfo.minImageCount, (int)createInfo.presentMode, createInfo.imageUsage);\n'
        '        auto res = Layer::ovkCreateSwapchainKHR(device, &createInfo, pAllocator, pSwapchain);\n'
        '        hp_lsfg_trace("swapchain created: %d", (int)res);\n')
CX = "src/context.cpp"
replace(CX, "LsContext::LsContext(", TR + "LsContext::LsContext(")
replace(CX, "    // initialize lsfg\n", '    hp_lsfg_trace("layer: frame images ready");\n    // initialize lsfg\n')
replace(CX, "    this->lsfgCtxId = std::shared_ptr<int32_t>(\n", '    hp_lsfg_trace("layer: backend initialized");\n    this->lsfgCtxId = std::shared_ptr<int32_t>(\n')
replace(CX, '    unsetenv("DISABLE_LSFG"); // NOLINT\n', '    unsetenv("DISABLE_LSFG"); // NOLINT\n    hp_lsfg_trace("layer: context created");\n')
replace(CX, "    // 1. copy swapchain image to frame_0/frame_1\n",
        '    const bool hpTrace = this->frameIdx < 3;\n    if (hpTrace) hp_lsfg_trace("frame %llu: copy in", (unsigned long long)this->frameIdx);\n'
        "    // 1. copy swapchain image to frame_0/frame_1\n")
replace(CX, "    for (size_t i = 0; i < (conf.multiplier - 1); ++i)\n        pass.renderSemaphores.at(i).importSyncFd(info.device, renderSemaphoreFds.at(i));\n",
        "    for (size_t i = 0; i < (conf.multiplier - 1); ++i)\n        pass.renderSemaphores.at(i).importSyncFd(info.device, renderSemaphoreFds.at(i));\n"
        '    if (hpTrace) hp_lsfg_trace("frame %llu: generated", (unsigned long long)this->frameIdx);\n')
replace(CX, "    this->frameIdx++;\n    return res;\n",
        '    if (hpTrace) hp_lsfg_trace("frame %llu: presented (%d)", (unsigned long long)this->frameIdx, (int)res);\n'
        "    this->frameIdx++;\n    return res;\n")

# ---- source list ---------------------------------------------------------------------------------
cpp = sorted(str(p.relative_to(out)) for p in out.rglob("*.cpp"))
with open(out / "sources.cmake", "w") as f:
    f.write("set(HP_LSFG_SOURCES\n" + "".join(f"  ${{LSFG_SRC}}/{p}\n" for p in cpp)
            + "  ${LSFG_SRC}/thirdparty/volk/volk.c\n)\n")

digest = hashlib.sha256((here / "prepare.py").read_bytes()).hexdigest()
(out / "PREPARE_SHA256").write_text(digest + "\n")
print(f"lsfg-vk prepared in {out}: {len(cpp) + 1} sources")
