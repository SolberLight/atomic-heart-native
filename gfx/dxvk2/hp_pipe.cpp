// hp_pipe.cpp - persistent VkPipelineCache for DXVK 2.7.1 on Android (copied into src/dxvk by prepare.py).
//
// The cache lives in DXVK_STATE_CACHE_PATH (the port's user folder, set in gfx/hp_d3d11.cpp) as
// dxvk2_pipeline.cache. It is loaded when the first pipeline of the game's device is created, saved in
// the background after 64 new pipelines when the last save is a minute old, when the app goes to the
// background (hp_dxvk_save_pipeline_cache, android_main.c) and when the device is destroyed.
// The driver checks the header (vendor, device, driver UUID) and ignores data from another driver.
#include <atomic>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "hp_pipe.h"
#include "../util/log/log.h"
#include "../util/util_env.h"
#include "../util/util_likely.h"
#include "../util/util_string.h"

namespace dxvk::hp {

  thread_local bool t_worker = false;

  namespace {
    constexpr size_t MaxLoadBytes = size_t(512) << 20;

    std::mutex              g_mu;           // creation and destruction
    std::mutex              g_saveMu;       // one save at a time
    std::atomic<VkDevice>   g_device{VK_NULL_HANDLE};
    std::atomic<VkPipelineCache> g_cache{VK_NULL_HANDLE};
    const vk::DeviceFn*     g_vk = nullptr;
    bool                    g_tried = false;
    std::string             g_path;
    std::atomic<uint32_t>   g_dirty{0};
    std::atomic<uint64_t>   g_compiled{0};
    std::atomic<int64_t>    g_lastSaveMs{0};
    std::atomic<bool>       g_saving{false};

    int64_t nowMs() {
      return int64_t(nowUs() / 1000u);
    }

    void saveLocked(const vk::DeviceFn* vk, VkPipelineCache cache, const char* why) {
      if (!vk || !cache || g_path.empty())
        return;
      size_t size = 0;
      if (vk->vkGetPipelineCacheData(vk->device(), cache, &size, nullptr) != VK_SUCCESS || !size)
        return;
      std::vector<char> data(size);
      if (vk->vkGetPipelineCacheData(vk->device(), cache, &size, data.data()) != VK_SUCCESS || !size)
        return;
      std::string tmp = g_path + ".tmp";
      { std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out || !out.write(data.data(), std::streamsize(size)))
          return;
      }
      if (std::rename(tmp.c_str(), g_path.c_str()) == 0)
        Logger::warn(str::format("hp: pipeline cache saved (", size >> 10, " KB, ", why, ")"));
    }
  }


  VkPipelineCache pipelineCache(const vk::DeviceFn* vk) {
    VkDevice dev = g_device.load(std::memory_order_acquire);

    if (likely(dev == vk->device()))
      return g_cache.load(std::memory_order_acquire);

    std::lock_guard lock(g_mu);

    // One cache, for the device that compiles a pipeline first; once that device is destroyed
    // (releasePipelineCache) the next one takes it. Devices alive at the same time compile without one.
    if (g_tried)
      return g_device.load() == vk->device() ? g_cache.load() : VK_NULL_HANDLE;

    g_tried = true;

    std::string dir = env::getEnvVar("DXVK_STATE_CACHE_PATH");
    std::vector<char> blob;

    if (!dir.empty()) {
      g_path = dir + (dir.back() == '/' ? "" : "/") + "dxvk2_pipeline.cache";

      std::ifstream in(g_path, std::ios::binary | std::ios::ate);

      if (in) {
        auto size = in.tellg();

        if (size > 0 && size_t(size) <= MaxLoadBytes) {
          blob.resize(size_t(size));
          in.seekg(0);

          if (!in.read(blob.data(), size))
            blob.clear();
        }
      }
    }

    VkPipelineCacheCreateInfo info = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    info.initialDataSize = blob.size();
    info.pInitialData = blob.empty() ? nullptr : blob.data();

    VkPipelineCache cache = VK_NULL_HANDLE;
    VkResult vr = vk->vkCreatePipelineCache(vk->device(), &info, nullptr, &cache);

    if (vr != VK_SUCCESS && !blob.empty()) {
      info.initialDataSize = 0;
      info.pInitialData = nullptr;
      blob.clear();
      vr = vk->vkCreatePipelineCache(vk->device(), &info, nullptr, &cache);
    }

    if (vr != VK_SUCCESS)
      cache = VK_NULL_HANDLE;

    Logger::warn(str::format("hp: pipeline cache ", g_path.empty() ? std::string("(no folder)") : g_path,
      cache ? (blob.empty() ? ": new" : str::format(": loaded ", blob.size() >> 10, " KB")) : std::string(": unavailable")));

    g_vk = vk;
    g_lastSaveMs.store(nowMs());
    g_cache.store(cache, std::memory_order_release);
    g_device.store(vk->device(), std::memory_order_release);
    return cache;
  }


  void noteCompiled(const vk::DeviceFn* vk) {
    if (g_device.load(std::memory_order_relaxed) != vk->device() || g_path.empty())
      return;

    g_compiled.fetch_add(1, std::memory_order_relaxed);

    if (g_dirty.fetch_add(1, std::memory_order_relaxed) + 1 < 64)
      return;

    int64_t now = nowMs();
    int64_t last = g_lastSaveMs.load(std::memory_order_relaxed);

    if (now - last < 60000 || !g_lastSaveMs.compare_exchange_strong(last, now))
      return;

    if (g_saving.exchange(true))
      return;

    g_dirty.store(0, std::memory_order_relaxed);

    std::thread([] {
      { std::lock_guard save(g_saveMu);
        std::lock_guard lock(g_mu);
        saveLocked(g_vk, g_cache.load(), "background");
      }
      g_saving.store(false);
    }).detach();
  }


  void releasePipelineCache(const vk::DeviceFn* vk) {
    std::lock_guard save(g_saveMu);
    std::lock_guard lock(g_mu);

    if (g_device.load() != vk->device())
      return;

    VkPipelineCache cache = g_cache.exchange(VK_NULL_HANDLE);
    g_device.store(VK_NULL_HANDLE);

    if (g_dirty.load())
      saveLocked(vk, cache, "device destroyed");

    if (cache)
      vk->vkDestroyPipelineCache(vk->device(), cache, nullptr);

    // The game creates a short-lived probe device before its real one: let the next device that
    // compiles a pipeline take the cache again (and reload what was just saved).
    g_vk = nullptr;
    g_dirty.store(0);
    g_tried = false;
  }

}

// android_main.c: the app goes to the background (it may be killed there)
extern "C" void hp_dxvk_save_pipeline_cache(void) {
  using namespace dxvk::hp;
  std::lock_guard save(g_saveMu);
  std::lock_guard lock(g_mu);

  if (g_dirty.exchange(0))
    saveLocked(g_vk, g_cache.load(), "app paused");
}

// Number of pipelines compiled into the cache this session (for logs)
extern "C" uint64_t hp_dxvk_pipelines_compiled(void) {
  return dxvk::hp::g_compiled.load(std::memory_order_relaxed);
}
