// hp_lsfg.cpp - liblsfg.so entry point: runs lsfg-vk 1.0.0's Vulkan layer in front of the port's driver.
//
// The port has no Vulkan loader with layer support (DXVK calls the driver it was given), so this file
// plays the loader's part for one layer: it hands DXVK a vkGetInstanceProcAddr that adds the layer
// link structures to vkCreateInstance/vkCreateDevice and forwards everything else to the layer, which
// forwards to the driver. It also replaces the parts of lsfg-vk that assume a Linux desktop: the
// configuration (from the launcher, not a toml file), the DXBC translation (libmain's DXVK) and the
// log (std::cerr -> runtime.log).
#include "hp_lsfg.h"

#include "config/config.hpp"
#include "extract/extract.hpp"
#include "extract/trans.hpp"
#include "layer.hpp"

#include <vulkan/vk_layer.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iostream>
#include <mutex>
#include <streambuf>
#include <string>
#include <utility>
#include <vector>

// lsfg-vk's layer entry points (src/layer.cpp)
PFN_vkVoidFunction layer_vkGetInstanceProcAddr(VkInstance instance, const char* pName);
PFN_vkVoidFunction layer_vkGetDeviceProcAddr(VkDevice device, const char* pName);

namespace {
    PFN_vkGetInstanceProcAddr g_next = nullptr;      // the driver
    PFN_vkGetDeviceProcAddr g_nextGdpa = nullptr;
    hp_lsfg_translate_fn g_translate = nullptr;
    hp_lsfg_log_fn g_log = nullptr;

    // std::cerr of this library (its own static libc++) -> runtime.log, one call per line
    class LogBuf : public std::streambuf {
    protected:
        int overflow(int c) override {
            if (c == traits_type::eof()) return 0;
            std::lock_guard lock(mu);
            if (c == '\n') flush();
            else line.push_back(static_cast<char>(c));
            return c;
        }
        std::streamsize xsputn(const char* s, std::streamsize n) override {
            for (std::streamsize i = 0; i < n; i++) overflow(static_cast<unsigned char>(s[i]));
            return n;
        }
    private:
        void flush() {
            if (!line.empty() && g_log) g_log(("[lsfg] " + line).c_str());
            line.clear();
        }
        std::mutex mu;
        std::string line;
    };
    LogBuf g_logBuf;

    VKAPI_ATTR VkResult VKAPI_CALL setDeviceLoaderData(VkDevice, void*) {
        return VK_SUCCESS; // no loader: dispatchable objects need no loader data
    }

    VKAPI_ATTR VkResult VKAPI_CALL shim_vkCreateInstance(const VkInstanceCreateInfo* pCreateInfo,
            const VkAllocationCallbacks* pAllocator, VkInstance* pInstance) {
        VkLayerInstanceLink link{};
        link.pfnNextGetInstanceProcAddr = g_next;
        VkLayerInstanceCreateInfo layerInfo{};
        layerInfo.sType = VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO;
        layerInfo.pNext = pCreateInfo->pNext;
        layerInfo.function = VK_LAYER_LINK_INFO;
        layerInfo.u.pLayerInfo = &link;
        VkInstanceCreateInfo info = *pCreateInfo;
        info.pNext = &layerInfo;
        auto create = reinterpret_cast<PFN_vkCreateInstance>(layer_vkGetInstanceProcAddr(nullptr, "vkCreateInstance"));
        VkResult res = create(&info, pAllocator, pInstance);
        if (res == VK_SUCCESS && !g_nextGdpa)
            g_nextGdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(g_next(*pInstance, "vkGetDeviceProcAddr"));
        return res;
    }

    VKAPI_ATTR VkResult VKAPI_CALL shim_vkCreateDevice(VkPhysicalDevice physicalDevice,
            const VkDeviceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkDevice* pDevice) {
        VkLayerDeviceLink link{};
        link.pfnNextGetInstanceProcAddr = g_next;
        link.pfnNextGetDeviceProcAddr = g_nextGdpa;
        VkLayerDeviceCreateInfo loaderData{};
        loaderData.sType = VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO;
        loaderData.pNext = pCreateInfo->pNext;
        loaderData.function = VK_LOADER_DATA_CALLBACK;
        loaderData.u.pfnSetDeviceLoaderData = setDeviceLoaderData;
        VkLayerDeviceCreateInfo layerInfo{};
        layerInfo.sType = VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO;
        layerInfo.pNext = &loaderData;
        layerInfo.function = VK_LAYER_LINK_INFO;
        layerInfo.u.pLayerInfo = &link;
        VkDeviceCreateInfo info = *pCreateInfo;
        info.pNext = &layerInfo;
        auto create = reinterpret_cast<PFN_vkCreateDevice>(layer_vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateDevice"));
        return create(physicalDevice, &info, pAllocator, pDevice);
    }

    VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL shim_vkGetInstanceProcAddr(VkInstance instance, const char* pName) {
        if (!std::strcmp(pName, "vkGetInstanceProcAddr"))
            return reinterpret_cast<PFN_vkVoidFunction>(shim_vkGetInstanceProcAddr);
        if (!std::strcmp(pName, "vkCreateInstance"))
            return reinterpret_cast<PFN_vkVoidFunction>(shim_vkCreateInstance);
        if (!std::strcmp(pName, "vkCreateDevice"))
            return reinterpret_cast<PFN_vkVoidFunction>(shim_vkCreateDevice);
        if (instance == VK_NULL_HANDLE)  // global functions: the layer knows the driver only once an instance exists
            return g_next(VK_NULL_HANDLE, pName);
        return layer_vkGetInstanceProcAddr(instance, pName);
    }
}

// ---- what lsfg-vk's config.cpp and trans.cpp provided -------------------------------------------
namespace Config {
    Configuration activeConf;
    void updateConfig(const std::string&) { }
    Configuration getConfig(const std::pair<std::string, std::string>&) { return activeConf; }
}

std::vector<uint8_t> Extract::translateShader(std::vector<uint8_t> bytecode) {
    uint8_t* spirv = nullptr;
    size_t size = 0;
    if (!g_translate || g_translate(bytecode.data(), bytecode.size(), &spirv, &size) != 0 || !spirv)
        throw std::runtime_error("DXBC translation failed");
    std::vector<uint8_t> code(spirv, spirv + size);
    std::free(spirv);
    return code;
}

// start-up trace points patched into lsfg-vk (prepare.py), with HP_LSFG_TRACE=1
static bool g_trace = false;
extern "C" void hp_lsfg_trace(const char* fmt, ...) {
    if (!g_trace || !g_log) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    g_log((std::string("[lsfg] trace: ") + buf).c_str());
}

// framegen's own Vulkan instance (core/instance.cpp) loads through the same driver
extern "C" __attribute__((visibility("default"))) PFN_vkGetInstanceProcAddr hp_lsfg_next_gipa(void) {
    return g_next;
}

extern "C" __attribute__((visibility("default")))
PFN_vkGetInstanceProcAddr hp_lsfg_setup(PFN_vkGetInstanceProcAddr next, const hp_lsfg_config* cfg,
                                        hp_lsfg_translate_fn translate, hp_lsfg_log_fn log) {
    g_next = next;
    g_translate = translate;
    g_log = log;
    std::cerr.rdbuf(&g_logBuf);
    const char* tr = std::getenv("HP_LSFG_TRACE");
    g_trace = tr && *tr == '1';

    auto& conf = Config::activeConf;
    conf.enable = true;
    conf.dll = cfg->dll ? cfg->dll : "";
    conf.multiplier = cfg->multiplier < 2 ? 2 : cfg->multiplier;
    conf.flowScale = cfg->flow_scale > 0.0F ? cfg->flow_scale : 1.0F;
    conf.performance = cfg->performance != 0;
    conf.hdr = false;
    conf.e_present = static_cast<VkPresentModeKHR>(cfg->present_mode);

    try {
        Extract::extractShaders();
    } catch (const std::exception& e) {
        std::cerr << "frame generation off: " << e.what() << '\n';
        conf.enable = false;
        return nullptr;
    }
    std::cerr << "frame generation " << conf.multiplier << "x, flow scale " << conf.flowScale
              << (conf.performance ? ", performance mode" : "") << ": shaders read from " << conf.dll << '\n';
    return shim_vkGetInstanceProcAddr;
}
