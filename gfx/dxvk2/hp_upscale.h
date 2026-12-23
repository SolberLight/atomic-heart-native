// hp_upscale.h - spatial upscaling in the present path (copied into src/dxvk by gfx/dxvk2/prepare.py).
//
// When the game renders below the output size (the launcher's render resolution, with the Android
// surface kept at the display's native size), DxvkSwapchainBlitter::present() hands the back buffer
// to Upscaler::run first: it renders an upscaled copy at output size with AMD FidelityFX FSR 1
// (EASU, then RCAS sharpening) or Qualcomm Snapdragon Game Super Resolution 1, and the blitter then
// presents that copy 1:1. HP_UPSCALER = fsr1 | sgsr (anything else: DXVK's own bilinear blit),
// HP_SHARPNESS = 0 (off) .. 3 (high).
#pragma once

#include <unordered_map>

#include "dxvk_device.h"
#include "dxvk_context.h"

namespace dxvk::hp {

  class Upscaler {
  public:
    Upscaler() = default;
    ~Upscaler();

    /// Replaces srcView/srcRect with an upscaled copy at dstRect's size, if upscaling is on and the
    /// source is smaller than the destination; otherwise leaves them untouched.
    void run(const Rc<DxvkDevice>& device, const Rc<DxvkCommandList>& ctx,
             Rc<DxvkImageView>& srcView, VkRect2D& srcRect, VkRect2D dstRect);

  private:
    struct Push {
      uint32_t con[16];   // FSR constants, or SGSR's viewport info in con[0..3]
      uint32_t sampler;   // linear clamp sampler (sampler heap index)
      float    sharpness; // SGSR edge sharpness
      uint32_t pad[2];
    };
    struct Target {
      Rc<DxvkImage> image;
      Rc<DxvkImageView> rtv, srv;
    };

    Rc<DxvkDevice> m_device;
    const DxvkPipelineLayout* m_layout = nullptr;
    Rc<DxvkSampler> m_sampler;
    std::unordered_map<uint64_t, VkPipeline> m_pipelines;
    Target m_a, m_b;
    bool m_logged = false;

    VkPipeline pipeline(int pass, VkFormat format);
    void ensure(Target& t, VkFormat format, VkExtent3D extent, VkColorSpaceKHR space);
    void draw(const Rc<DxvkCommandList>& ctx, VkPipeline pipe, const Target& dst,
              const Rc<DxvkImageView>& src, const Push& push);
  };

}
