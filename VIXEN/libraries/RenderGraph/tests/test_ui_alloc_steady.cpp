// test_ui_alloc_steady.cpp — qa-perf-20261218-007: a steady HUD frame makes no device allocations.
//
// Runs ~64 frames of a small RmlUi document whose bound value changes every frame (so RmlUi
// recompiles geometry every frame, as the {{tick}} HUD does) plus three MSDF text batches (real glyphs) per frame,
// and asserts that after an 8-frame warm-up no vkAllocateMemory / vkFreeMemory is issued.
//
// The count is taken by defining vkAllocateMemory / vkFreeMemory in this executable: the static
// RenderGraph library resolves to them at link time and they forward to the driver. That needs a
// dynamic Vulkan loader, so the witness is Linux-only; the native Windows route counts the same
// calls with the benchmark interposer.
//
// Needs a Vulkan device (queued GPU job). Counts are device independent; timing is not measured.

#include <gtest/gtest.h>

#include <RmlUi/Core.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/ElementDocument.h>

#include "Text/Abi.h"
#include "Text/GlyphAtlas.h"
#include "Text/RmlFontEngine.h"
#include "Ui/VixenRmlRenderInterface.h"
#include "Ui/VixenRmlSystemInterface.h"
#include "VulkanGlobalNames.h"

#include <vulkan/vulkan.h>

#include <array>
#include <string_view>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#if defined(__linux__)

namespace {
std::atomic<uint32_t> gAllocations{0};
std::atomic<uint32_t> gFrees{0};
}

extern "C" {
VKAPI_ATTR VkResult VKAPI_CALL vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo* info,
                                                const VkAllocationCallbacks* callbacks, VkDeviceMemory* memory) {
    static const auto real = reinterpret_cast<PFN_vkAllocateMemory>(vkGetDeviceProcAddr(device, "vkAllocateMemory"));
    const VkResult result = real(device, info, callbacks, memory);
    if (result == VK_SUCCESS) ++gAllocations;
    return result;
}
VKAPI_ATTR void VKAPI_CALL vkFreeMemory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks* callbacks) {
    static const auto real = reinterpret_cast<PFN_vkFreeMemory>(vkGetDeviceProcAddr(device, "vkFreeMemory"));
    if (memory != VK_NULL_HANDLE) ++gFrees;
    real(device, memory, callbacks);
}
}

namespace {
#define VK_OK(expr) ASSERT_EQ((expr), VK_SUCCESS) << #expr

struct TickModel {
    int tick = 0;
};
} // namespace

TEST(UiAllocSteady, SteadyHudFramesAllocateNothing) {
    constexpr uint32_t kWidth = 640, kHeight = 360, kFrames = 64, kWarmup = 8;

    VixenSelectWslGpuIcd();
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "test_ui_alloc_steady";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    VK_OK(vkCreateInstance(&ici, nullptr, &instance));
    uint32_t gpuCount = 0;
    vkEnumeratePhysicalDevices(instance, &gpuCount, nullptr);
    ASSERT_GT(gpuCount, 0u);
    std::vector<VkPhysicalDevice> gpus(gpuCount);
    vkEnumeratePhysicalDevices(instance, &gpuCount, gpus.data());
    VkPhysicalDevice gpu = gpus[0];
    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &familyCount, families.data());
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < familyCount; ++i)
        if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { family = i; break; }
    ASSERT_NE(family, UINT32_MAX);
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    VkDevice device = VK_NULL_HANDLE;
    VK_OK(vkCreateDevice(gpu, &dci, nullptr, &device));
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(device, family, 0, &queue);
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(gpu, &memProps);
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = family;
    VkCommandPool pool = VK_NULL_HANDLE;
    VK_OK(vkCreateCommandPool(device, &cpci, nullptr, &pool));

    auto findMemory = [&](uint32_t bits, VkMemoryPropertyFlags want) {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & want) == want) return i;
        return UINT32_MAX;
    };
    VkImageCreateInfo imci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imci.imageType = VK_IMAGE_TYPE_2D;
    imci.format = VK_FORMAT_R8G8B8A8_UNORM;
    imci.extent = {kWidth, kHeight, 1};
    imci.mipLevels = 1;
    imci.arrayLayers = 1;
    imci.samples = VK_SAMPLE_COUNT_1_BIT;
    imci.tiling = VK_IMAGE_TILING_OPTIMAL;
    imci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImage target = VK_NULL_HANDLE;
    VK_OK(vkCreateImage(device, &imci, nullptr, &target));
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device, target, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = findMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    ASSERT_NE(mai.memoryTypeIndex, UINT32_MAX);
    VkDeviceMemory targetMemory = VK_NULL_HANDLE;
    VK_OK(vkAllocateMemory(device, &mai, nullptr, &targetMemory));
    VK_OK(vkBindImageMemory(device, target, targetMemory, 0));
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = target;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = VK_FORMAT_R8G8B8A8_UNORM;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView targetView = VK_NULL_HANDLE;
    VK_OK(vkCreateImageView(device, &vci, nullptr, &targetView));

    VkAttachmentDescription color{};
    color.format = VK_FORMAT_R8G8B8A8_UNORM;
    color.samples = VK_SAMPLE_COUNT_1_BIT;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    color.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    const VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkRenderPassCreateInfo rpci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpci.attachmentCount = 1;
    rpci.pAttachments = &color;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &sub;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VK_OK(vkCreateRenderPass(device, &rpci, nullptr, &renderPass));
    VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fci.renderPass = renderPass;
    fci.attachmentCount = 1;
    fci.pAttachments = &targetView;
    fci.width = kWidth;
    fci.height = kHeight;
    fci.layers = 1;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VK_OK(vkCreateFramebuffer(device, &fci, nullptr, &framebuffer));

    // Readback of the last frame: its FNV hash is the pixel witness compared between base and tip.
    const VkDeviceSize frameBytes = VkDeviceSize{kWidth} * kHeight * 4;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = frameBytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer readback = VK_NULL_HANDLE;
    VK_OK(vkCreateBuffer(device, &bci, nullptr, &readback));
    vkGetBufferMemoryRequirements(device, readback, &req);
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = findMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    ASSERT_NE(mai.memoryTypeIndex, UINT32_MAX);
    VkDeviceMemory readbackMemory = VK_NULL_HANDLE;
    VK_OK(vkAllocateMemory(device, &mai, nullptr, &readbackMemory));
    VK_OK(vkBindBufferMemory(device, readback, readbackMemory, 0));

    Vixen::Ui::VixenRmlSystemInterface systemInterface;
    Vixen::Ui::VixenRmlRenderInterface renderInterface;
    Vixen::Text::RmlFontEngine fontEngine;
    // Stand-in for the graph's one-shot submission point: submit, wait, run the release, free.
    auto submitOneShot = [&](VkCommandPool oneShotPool, VkCommandBuffer oneShot, std::function<void()> release) {
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &oneShot;
        const bool ok = vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS &&
                        vkQueueWaitIdle(queue) == VK_SUCCESS;
        release();
        vkFreeCommandBuffers(device, oneShotPool, 1, &oneShot);
        return ok;
    };
    renderInterface.Init(device, gpu, queue, family, memProps, pool, renderPass, submitOneShot);
    Rml::SetSystemInterface(&systemInterface);
    Rml::SetRenderInterface(&renderInterface);
    Rml::SetFontEngineInterface(&fontEngine);
    ASSERT_TRUE(Rml::Initialise());
    ASSERT_TRUE(Rml::LoadFontFace("assets/ui/LatoLatin-Regular.ttf"));
    Rml::Context* context = Rml::CreateContext("ui_alloc_steady", Rml::Vector2i(kWidth, kHeight));
    ASSERT_NE(context, nullptr);

    TickModel model;
    Rml::DataModelConstructor constructor = context->CreateDataModel("steady");
    ASSERT_TRUE(static_cast<bool>(constructor));
    constructor.Bind("tick", &model.tick);
    Rml::DataModelHandle handle = constructor.GetModelHandle();
    const std::string rml =
        "<rml><head><style>body{font-family:LatoLatin;font-size:20px;color:white;}"
        "div{background-color:#335577;margin:4px;padding:4px;width:240px;}</style></head>"
        "<body data-model=\"steady\"><div>tick {{tick}}</div><div>static panel</div></body></rml>";
    Rml::ElementDocument* doc = context->LoadDocumentFromMemory(rml);
    ASSERT_NE(doc, nullptr);
    doc->Show();

    // Real glyphs from the real font atlas: three text batches per frame, so batches 2 and 3 sit at
    // non-zero arena offsets (descriptors {arena buffer, offset, size} instead of {buffer, 0, WHOLE}).
    const Rml::FontFaceHandle font = fontEngine.GetFontFaceHandle(
        "LatoLatin", Rml::Style::FontStyle::Normal, Rml::Style::FontWeight::Normal, 26);
    ASSERT_NE(font, 0);
    Vixen::Text::GlyphAtlas* atlas = fontEngine.GetGlyphAtlas(font);
    ASSERT_NE(atlas, nullptr);
    auto rgba = [](std::uint32_t r, std::uint32_t g, std::uint32_t b) { return r | (g << 8u) | (b << 16u) | 0xff000000u; };
    const std::array<Vixen::Text::SpanStyle, 2> styles{{{rgba(235, 242, 255), 0.0f, 0.0f, 0u}, {rgba(255, 206, 92), 0.12f, 0.0f, 0u}}};
    const std::array<Vixen::Text::SpanAnim, 2> animations{{{Vixen::Text::TextAnimationKind::None, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f},
                                                          {Vixen::Text::TextAnimationKind::None, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f}}};
    std::array<std::vector<Vixen::Text::GlyphInstance>, 3> batches;
    const char* const texts[3] = {"HUD: READY 0123", "Second batch: tick", "Third BATCH {} offsets"};
    for (int i = 0; i < 3; ++i) {
        const std::string_view text = texts[i];
        fontEngine.BuildGlyphInstances(font, Rml::StringView(text.data(), text.data() + text.size()),
                                       Rml::Vector2f(28.0f, 150.0f + 40.0f * static_cast<float>(i)),
                                       static_cast<std::uint32_t>(i & 1), 0.0f, batches[i]);
        ASSERT_FALSE(batches[i].empty());
    }

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VK_OK(vkAllocateCommandBuffers(device, &cbai, &cmd));

    uint32_t steadyAllocations = 0, steadyFrees = 0, totalAllocations = 0;
    uint32_t allocBase = 0, freeBase = 0;
    for (uint32_t frame = 0; frame < kFrames; ++frame) {
        if (frame == kWarmup) { allocBase = gAllocations.load(); freeBase = gFrees.load(); }
        ++model.tick;
        handle.DirtyVariable("tick");
        context->Update();

        VK_OK(vkResetCommandBuffer(cmd, 0));
        VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        VK_OK(vkBeginCommandBuffer(cmd, &cbbi));
        VkClearValue clear{};
        VkRenderPassBeginInfo rpbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rpbi.renderPass = renderPass;
        rpbi.framebuffer = framebuffer;
        rpbi.renderArea = {{0, 0}, {kWidth, kHeight}};
        rpbi.clearValueCount = 1;
        rpbi.pClearValues = &clear;
        vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        renderInterface.BeginFrame(cmd, {kWidth, kHeight});
        context->Render();
        for (const auto& batch : batches)
            renderInterface.DrawTextInstances(*atlas, batch, styles, animations, 0.016f * static_cast<float>(frame));
        vkCmdEndRenderPass(cmd);
        if (frame == kFrames - 1) {
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {kWidth, kHeight, 1};
            vkCmdCopyImageToBuffer(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
        }
        VK_OK(vkEndCommandBuffer(cmd));
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        VK_OK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
        VK_OK(vkQueueWaitIdle(queue));
    }
    steadyAllocations = gAllocations.load() - allocBase;
    steadyFrees = gFrees.load() - freeBase;
    totalAllocations = gAllocations.load();
    std::printf("UIALLOC frames=%u warmup=%u steady_allocations=%u steady_frees=%u total_allocations=%u\n",
                kFrames, kWarmup, steadyAllocations, steadyFrees, totalAllocations);

    {
        void* mapped = nullptr;
        VK_OK(vkMapMemory(device, readbackMemory, 0, frameBytes, 0, &mapped));
        std::uint64_t hash = 1469598103934665603ULL;
        const auto* bytes = static_cast<const unsigned char*>(mapped);
        for (VkDeviceSize i = 0; i < frameBytes; ++i) hash = (hash ^ bytes[i]) * 1099511628211ULL;
        std::printf("UIALLOC-PIXELS %016llx %llu\n", static_cast<unsigned long long>(hash), static_cast<unsigned long long>(frameBytes));
        vkUnmapMemory(device, readbackMemory);
    }
    vkDeviceWaitIdle(device);
    Rml::RemoveContext("ui_alloc_steady");
    Rml::Shutdown();
    renderInterface.Shutdown();
    vkDestroyFramebuffer(device, framebuffer, nullptr);
    vkDestroyRenderPass(device, renderPass, nullptr);
    vkDestroyImageView(device, targetView, nullptr);
    vkDestroyImage(device, target, nullptr);
    vkFreeMemory(device, targetMemory, nullptr);
    vkDestroyBuffer(device, readback, nullptr);
    vkFreeMemory(device, readbackMemory, nullptr);
    vkDestroyCommandPool(device, pool, nullptr);
    vkDestroyDevice(device, nullptr);
    vkDestroyInstance(instance, nullptr);

    EXPECT_EQ(steadyAllocations, 0u) << "vkAllocateMemory calls in frames " << kWarmup << ".." << kFrames - 1;
    EXPECT_EQ(steadyFrees, 0u) << "vkFreeMemory calls in frames " << kWarmup << ".." << kFrames - 1;
}

#else
TEST(UiAllocSteady, SteadyHudFramesAllocateNothing) {
    GTEST_SKIP() << "Linux-only: counts vkAllocateMemory by interposing it in the test executable.";
}
#endif

// R881: a refused arena block is reported once with its location and size, never silently.
TEST(UiHostArenaRefusal, RefusedBlockLogsOnce) {
    Vixen::Ui::UiHostArena arena;
    arena.Init(nullptr, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, 4096);  // no allocator: every block is refused
    testing::internal::CaptureStderr();
    EXPECT_FALSE(arena.Allocate(128));
    EXPECT_FALSE(arena.Allocate(128));
    EXPECT_FALSE(arena.Allocate(128));
    const std::string logged = testing::internal::GetCapturedStderr();
    EXPECT_EQ(arena.RefusedBlocks(), 3u);
    const std::string needle = "allocator refused a block of 4096 bytes";
    size_t count = 0;
    for (size_t at = logged.find(needle); at != std::string::npos; at = logged.find(needle, at + 1)) ++count;
    EXPECT_EQ(count, 1u) << logged;
    EXPECT_NE(logged.find("UiHostArena::AddBlock"), std::string::npos) << logged;
}
