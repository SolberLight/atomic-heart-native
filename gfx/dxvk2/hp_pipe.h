// hp_pipe.h - pipeline creation hooks for DXVK 2.7.1 on Android (copied into src/dxvk by prepare.py).
//
// Every vkCreate*Pipelines call of the pipeline code goes through here, so that
//   - the compile time reaches the port (hp_stutter_add_pipe: on-screen compile indicator, HP_STUTTER),
//   - the driver gets a VkPipelineCache that is kept on disk (DXVK passes none; Turnip's own disk
//     cache is not available on Android, so every launch would compile every pipeline again).
//
// Kinds passed to hp_stutter_add_pipe:
//   0 graphics pipeline or shader library compiled on the game's own threads (can stall a frame)
//   1 compute pipeline compiled on the game's own threads (can stall a frame)
//   2 anything compiled by a DXVK compiler worker (background, does not stall a frame)
//   3 pipeline link or a small fixed-function library (fast, not a compile)
#pragma once

#include <chrono>
#include <cstdint>

#include "dxvk_include.h"

extern "C" __attribute__((weak)) void hp_stutter_add_pipe(int kind, uint64_t us);

namespace dxvk::hp {

  /** True on DXVK's compiler worker threads (set in DxvkPipelineWorkers::runWorker) */
  extern thread_local bool t_worker;

  /** The device's persistent pipeline cache, or VK_NULL_HANDLE */
  VkPipelineCache pipelineCache(const vk::DeviceFn* vk);

  /** A pipeline was compiled: saves the cache now and then */
  void noteCompiled(const vk::DeviceFn* vk);

  /** The device goes away: save and destroy its cache */
  void releasePipelineCache(const vk::DeviceFn* vk);

  inline uint64_t nowUs() {
    return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
  }

  inline void report(int kind, uint64_t t0) {
    int k = kind == 3 ? 3 : (t_worker ? 2 : kind);
    if (hp_stutter_add_pipe)
      hp_stutter_add_pipe(k, nowUs() - t0);
  }

  inline VkResult createGraphics(const Rc<vk::DeviceFn>& vk, int kind,
      const VkGraphicsPipelineCreateInfo* info, VkPipeline* pipeline, bool useCache = true) {
    uint64_t t0 = nowUs();
    VkResult vr = vk->vkCreateGraphicsPipelines(vk->device(),
      useCache ? pipelineCache(vk.ptr()) : VK_NULL_HANDLE, 1, info, nullptr, pipeline);
    report(kind, t0);
    if (vr == VK_SUCCESS && kind != 3)
      noteCompiled(vk.ptr());
    return vr;
  }

  inline VkResult createCompute(const Rc<vk::DeviceFn>& vk,
      const VkComputePipelineCreateInfo* info, VkPipeline* pipeline) {
    uint64_t t0 = nowUs();
    VkResult vr = vk->vkCreateComputePipelines(vk->device(),
      pipelineCache(vk.ptr()), 1, info, nullptr, pipeline);
    report(1, t0);
    if (vr == VK_SUCCESS)
      noteCompiled(vk.ptr());
    return vr;
  }

}
