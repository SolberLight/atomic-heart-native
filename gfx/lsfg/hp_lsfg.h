/* hp_lsfg.h - interface between libmain.so and liblsfg.so (frame generation, gfx/lsfg).
 *
 * liblsfg.so holds lsfg-vk 1.0.0 (MIT): its Vulkan layer and frame generation backend, with volk and
 * pe-parse. It is a separate library so that volk's global vk* function pointers never meet the
 * port's own Vulkan symbols, and it is only loaded when frame generation is on. The frame generation
 * shaders come from the player's own Lossless.dll (Lossless Scaling), read at start-up; nothing of
 * Lossless Scaling ships with the port.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct hp_lsfg_config {
    uint32_t multiplier;  /* frames shown per rendered frame: 2 = one generated frame in between */
    float flow_scale;     /* resolution of the motion estimation, 0.25-1.0 (lower = cheaper) */
    int performance;      /* the lighter LSFG 3.1 variant */
    int present_mode;     /* VkPresentModeKHR enforced on the swapchain (FIFO paces the frames) */
    const char* dll;      /* path of the player's Lossless.dll */
} hp_lsfg_config;

/* DXBC compute shader -> SPIR-V (malloc'd into *spirv), 0 on success. Implemented in libmain with
 * DXVK 2.7.1's DXBC compiler (gfx/dxvk2/hp_lsfg_trans.cpp). */
typedef int (*hp_lsfg_translate_fn)(const uint8_t* dxbc, size_t size, uint8_t** spirv, size_t* spirv_size);
typedef void (*hp_lsfg_log_fn)(const char* line);

/* Reads the shaders from cfg->dll and returns the vkGetInstanceProcAddr to hand to DXVK in place of
 * `next` (the driver's), with the frame generation layer in between; NULL if it can't run (the
 * reason is logged). Call once, before the first Vulkan instance is created. */
typedef PFN_vkGetInstanceProcAddr (*hp_lsfg_setup_fn)(PFN_vkGetInstanceProcAddr next, const hp_lsfg_config* cfg,
                                                     hp_lsfg_translate_fn translate, hp_lsfg_log_fn log);
PFN_vkGetInstanceProcAddr hp_lsfg_setup(PFN_vkGetInstanceProcAddr next, const hp_lsfg_config* cfg,
                                        hp_lsfg_translate_fn translate, hp_lsfg_log_fn log);

#ifdef __cplusplus
}
#endif
