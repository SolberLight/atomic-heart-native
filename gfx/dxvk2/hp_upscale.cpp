// hp_upscale.cpp - see hp_upscale.h. The passes follow DxvkSwapchainBlitter's own HUD pass: render into an
// image at output size with a built-in graphics pipeline (fullscreen triangle, sampler heap layout),
// then make it shader-readable for the next pass or the blitter's 1:1 present.
#include "hp_upscale.h"

#include <cmath>
#include <cstdlib>
#include <cstring>

#include "../util/log/log.h"
#include "../util/util_string.h"

#include <dxvk_present_vert.h>
#include <hp_fsr_easu.h>
#include <hp_fsr_rcas.h>
#include <hp_sgsr1.h>

// FSR 1 constants on the CPU (AMD FidelityFX FSR 1.0, MIT; the GLSL side is in shaders/hp_fsr_*.frag)
#define A_CPU 1
#include "shaders/ffx_a.h"
#include "shaders/ffx_fsr1.h"

namespace dxvk::hp {

  namespace {
    enum class Mode { Off, Fsr1, Sgsr1 };
    enum Pass { PassEasu = 0, PassRcas = 1, PassSgsr = 2 };

    struct Config {
      Mode mode = Mode::Off;
      int sharpness = 2;
    };

    const Config& config() {
      static const Config c = [] {
        Config r;
        if (const char* m = std::getenv("HP_UPSCALER")) {
          if (!std::strcmp(m, "fsr1")) r.mode = Mode::Fsr1;
          else if (!std::strcmp(m, "sgsr")) r.mode = Mode::Sgsr1;
        }
        if (const char* s = std::getenv("HP_SHARPNESS"); s && *s)
          r.sharpness = std::min(3, std::max(0, std::atoi(s)));
        return r;
      }();
      return c;
    }

    // sharpness 0..3: FSR RCAS in stops (lower = sharper; 0 skips RCAS), SGSR's edge sharpness
    constexpr float RcasStops[4] = { 0.0f, 1.0f, 0.5f, 0.2f };
    constexpr float SgsrEdge[4]  = { 1.0f, 1.5f, 2.0f, 2.5f };

    uint32_t bits(float f) { uint32_t u; std::memcpy(&u, &f, sizeof u); return u; }
  }


  Upscaler::~Upscaler() {
    if (m_device == nullptr)
      return;
    auto vk = m_device->vkd();
    for (const auto& p : m_pipelines)
      vk->vkDestroyPipeline(vk->device(), p.second, nullptr);
  }


  void Upscaler::run(const Rc<DxvkDevice>& device, const Rc<DxvkCommandList>& ctx,
                     Rc<DxvkImageView>& srcView, VkRect2D& srcRect, VkRect2D dstRect) {
    const Config& c = config();
    if (c.mode == Mode::Off)
      return;
    if (srcRect.extent.width >= dstRect.extent.width || srcRect.extent.height >= dstRect.extent.height)
      return;
    if (srcView->image()->info().sampleCount != VK_SAMPLE_COUNT_1_BIT)
      return;

    if (m_device == nullptr) {
      m_device = device;
      static const std::array<DxvkDescriptorSetLayoutBinding, 1> bindings = {{
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT },
      }};
      m_layout = device->createBuiltInPipelineLayout(DxvkPipelineLayoutFlag::UsesSamplerHeap,
        VK_SHADER_STAGE_FRAGMENT_BIT, sizeof(Push), bindings.size(), bindings.data());

      DxvkSamplerKey samplerInfo = { };
      samplerInfo.setFilter(VK_FILTER_LINEAR, VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST);
      samplerInfo.setAddressModes(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
      samplerInfo.setUsePixelCoordinates(false);
      m_sampler = device->createSampler(samplerInfo);
    }

    const VkFormat format = srcView->info().format;
    const VkColorSpaceKHR space = srcView->image()->info().colorSpace;
    const VkExtent3D srcExtent = srcView->mipLevelExtent(0u);
    const VkExtent3D outExtent = { dstRect.extent.width, dstRect.extent.height, 1u };
    const bool rcas = c.mode == Mode::Fsr1 && c.sharpness > 0;

    if (!m_logged) {
      m_logged = true;
      Logger::warn(str::format("hp: upscaling ", srcRect.extent.width, "x", srcRect.extent.height, " -> ",
        outExtent.width, "x", outExtent.height, c.mode == Mode::Fsr1 ? " with FSR 1" : " with Snapdragon GSR 1",
        ", sharpness ", c.sharpness));
    }

    Push push = { };
    push.sampler = m_sampler->getDescriptor().samplerIndex;
    push.sharpness = SgsrEdge[c.sharpness];

    ensure(m_a, format, outExtent, space);
    if (c.mode == Mode::Fsr1) {
      FsrEasuCon(&push.con[0], &push.con[4], &push.con[8], &push.con[12],
        AF1(srcRect.extent.width), AF1(srcRect.extent.height),
        AF1(srcExtent.width), AF1(srcExtent.height),
        AF1(outExtent.width), AF1(outExtent.height));
      draw(ctx, pipeline(PassEasu, format), m_a, srcView, push);

      if (rcas) {
        ensure(m_b, format, outExtent, space);
        Push rp = push;
        std::memset(rp.con, 0, sizeof rp.con);
        FsrRcasCon(&rp.con[0], AF1(RcasStops[c.sharpness]));
        draw(ctx, pipeline(PassRcas, format), m_b, m_a.srv, rp);
      }
    } else {
      push.con[0] = bits(1.0f / float(srcExtent.width));
      push.con[1] = bits(1.0f / float(srcExtent.height));
      push.con[2] = bits(float(srcExtent.width));
      push.con[3] = bits(float(srcExtent.height));
      draw(ctx, pipeline(PassSgsr, format), m_a, srcView, push);
    }

    ctx->track(m_sampler);
    srcView = rcas ? m_b.srv : m_a.srv;
    srcRect = { { 0, 0 }, { outExtent.width, outExtent.height } };
  }


  VkPipeline Upscaler::pipeline(int pass, VkFormat format) {
    uint64_t key = (uint64_t(pass) << 32) | uint64_t(format);
    auto it = m_pipelines.find(key);
    if (it != m_pipelines.end())
      return it->second;

    util::DxvkBuiltInGraphicsState state = { };
    state.vs = util::DxvkBuiltInShaderStage(dxvk_present_vert, nullptr);
    state.fs = pass == PassEasu ? util::DxvkBuiltInShaderStage(hp_fsr_easu, nullptr)
             : pass == PassRcas ? util::DxvkBuiltInShaderStage(hp_fsr_rcas, nullptr)
             :                    util::DxvkBuiltInShaderStage(hp_sgsr1, nullptr);
    state.colorFormat = format;

    VkPipeline p = m_device->createBuiltInGraphicsPipeline(m_layout, state);
    m_pipelines.insert({ key, p });
    return p;
  }


  void Upscaler::ensure(Target& t, VkFormat format, VkExtent3D extent, VkColorSpaceKHR space) {
    if (t.image != nullptr && t.image->info().extent == extent && t.image->info().format == format
     && t.image->info().colorSpace == space)
      return;

    DxvkImageCreateInfo imageInfo = { };
    imageInfo.type          = VK_IMAGE_TYPE_2D;
    imageInfo.format        = format;
    imageInfo.sampleCount   = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.extent        = extent;
    imageInfo.mipLevels     = 1;
    imageInfo.numLayers     = 1;
    imageInfo.usage         = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imageInfo.stages        = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    imageInfo.access        = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
                            | VK_ACCESS_SHADER_READ_BIT;
    imageInfo.tiling        = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.layout        = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    imageInfo.colorSpace    = space;
    imageInfo.debugName     = "hp upscale";
    t.image = m_device->createImage(imageInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    DxvkImageViewKey viewInfo = { };
    viewInfo.viewType   = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format     = format;
    viewInfo.aspects    = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.mipIndex   = 0u;
    viewInfo.mipCount   = 1u;
    viewInfo.layerIndex = 0u;
    viewInfo.layerCount = 1u;
    viewInfo.usage      = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    t.rtv = t.image->createView(viewInfo);
    viewInfo.usage      = VK_IMAGE_USAGE_SAMPLED_BIT;
    t.srv = t.image->createView(viewInfo);
  }


  void Upscaler::draw(const Rc<DxvkCommandList>& ctx, VkPipeline pipe, const Target& dst,
                      const Rc<DxvkImageView>& src, const Push& push) {
    VkExtent3D extent = dst.image->info().extent;
    VkImageLayout renderLayout = dst.rtv->getLayout();

    VkImageMemoryBarrier2 barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = renderLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = dst.image->handle();
    barrier.subresourceRange = dst.rtv->imageSubresources();

    VkDependencyInfo depInfo = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
    depInfo.imageMemoryBarrierCount = 1;
    depInfo.pImageMemoryBarriers = &barrier;
    ctx->cmdPipelineBarrier(DxvkCmdBuffer::ExecBuffer, &depInfo);
    dst.image->trackInitialization(barrier.subresourceRange);

    VkRenderingAttachmentInfo attachmentInfo = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    attachmentInfo.imageView = dst.rtv->handle();
    attachmentInfo.imageLayout = renderLayout;
    attachmentInfo.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachmentInfo.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

    VkRenderingInfo renderInfo = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    renderInfo.renderArea.offset = { 0u, 0u };
    renderInfo.renderArea.extent = { extent.width, extent.height };
    renderInfo.layerCount = 1u;
    renderInfo.colorAttachmentCount = 1;
    renderInfo.pColorAttachments = &attachmentInfo;
    ctx->cmdBeginRendering(&renderInfo);

    VkViewport viewport = { 0.0f, 0.0f, float(extent.width), float(extent.height), 0.0f, 0.0f };
    ctx->cmdSetViewport(1, &viewport);
    VkRect2D scissor = { { 0, 0 }, { extent.width, extent.height } };
    ctx->cmdSetScissor(1, &scissor);

    ctx->cmdBindPipeline(DxvkCmdBuffer::ExecBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    DxvkDescriptorWrite descriptor = { };
    descriptor.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    descriptor.descriptor = src->getDescriptor();
    ctx->bindResources(DxvkCmdBuffer::ExecBuffer, m_layout, 1u, &descriptor, sizeof(push), &push);
    ctx->cmdDraw(3, 1, 0, 0);
    ctx->cmdEndRendering();

    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
    barrier.oldLayout = renderLayout;
    barrier.newLayout = dst.image->info().layout;
    ctx->cmdPipelineBarrier(DxvkCmdBuffer::ExecBuffer, &depInfo);

    ctx->track(src->image(), DxvkAccess::Read);
    ctx->track(dst.image, DxvkAccess::Write);
  }

}
