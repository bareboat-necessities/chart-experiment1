#include "renderer.hpp"

#include "mesh.hpp"
#include "terrain_frag_spv.hpp"
#include "terrain_vert_spv.hpp"
#include "water_frag_spv.hpp"
#include "water_vert_spv.hpp"

#include <vulkan/vulkan.h>
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace harbor {
namespace {

constexpr std::uint64_t noTimeout = std::numeric_limits<std::uint64_t>::max();
constexpr std::uint32_t variableExtent = std::numeric_limits<std::uint32_t>::max();
constexpr std::size_t framesInFlight = 2;
// Match the linear RGB haze in terrain.frag and water.frag.
constexpr std::array underwaterHaze{0.019F, 0.100F, 0.133F};

static_assert(offsetof(Vertex, nx) == 12 && offsetof(Vertex, material) == 24);
static_assert(sizeof(Vertex) == 28);
static_assert(offsetof(Frame, eye) == 64 && offsetof(Frame, depthExaggeration) == 76);
static_assert(offsetof(Frame, fogDistance) == 80 && offsetof(Frame, depthRange) == 84);
static_assert(offsetof(Frame, style) == 88 && offsetof(Frame, landExaggeration) == 92);
static_assert(sizeof(Frame) == 96);

template<class T>
T vkInfo(VkStructureType type) {
    T info{};
    info.sType = type;
    return info;
}

void check(VkResult result, const char* operation) {
    if (result != VK_SUCCESS) {
        throw std::runtime_error(std::string(operation) +
                                 " failed (Vulkan result " + std::to_string(result) + ")");
    }
}

template<class T, class Query>
std::vector<T> enumerate(Query query, const char* operation) {
    for (;;) {
        std::uint32_t count = 0;
        check(query(&count, nullptr), operation);
        if (count == 0) return {};
        std::vector<T> entries(count);
        const VkResult result = query(&count, entries.data());
        if (result == VK_INCOMPLETE) continue;
        check(result, operation);
        entries.resize(count);
        return entries;
    }
}

VKAPI_ATTR VkBool32 VKAPI_CALL validationMessage(
    VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT,
    const VkDebugUtilsMessengerCallbackDataEXT* callback, void*) {
    std::fprintf(stderr, "Vulkan validation: %s\n", callback->pMessage);
    return VK_FALSE;
}

struct QueueFamilies {
    std::uint32_t graphics;
    std::uint32_t present;
};

std::optional<QueueFamilies> findQueues(VkPhysicalDevice device, VkSurfaceKHR surface) {
    std::uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
    std::vector<VkQueueFamilyProperties> properties(count);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, properties.data());
    std::optional<std::uint32_t> graphics;
    std::optional<std::uint32_t> present;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (properties[i].queueCount == 0) continue;
        VkBool32 presents = VK_FALSE;
        check(vkGetPhysicalDeviceSurfaceSupportKHR(device, i, surface, &presents),
              "Querying Vulkan presentation support");
        const bool renders = (properties[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
        if (presents && renders) return QueueFamilies{i, i};
        if (renders && !graphics) graphics = i;
        if (presents && !present) present = i;
    }
    if (graphics && present) return QueueFamilies{*graphics, *present};
    return std::nullopt;
}

VkFormat findDepthFormat(VkPhysicalDevice device) {
    for (const auto format : {VK_FORMAT_D32_SFLOAT, VK_FORMAT_D24_UNORM_S8_UINT,
                              VK_FORMAT_D16_UNORM}) {
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(device, format, &properties);
        if (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            return format;
        }
    }
    return VK_FORMAT_UNDEFINED;
}

std::vector<VkSurfaceFormatKHR> surfaceFormats(VkPhysicalDevice device, VkSurfaceKHR surface) {
    return enumerate<VkSurfaceFormatKHR>(
        [=](auto* count, VkSurfaceFormatKHR* entries) {
            return vkGetPhysicalDeviceSurfaceFormatsKHR(device, surface, count, entries);
        }, "Querying Vulkan surface formats");
}

bool isSrgb(VkFormat format) {
    return format == VK_FORMAT_B8G8R8A8_SRGB || format == VK_FORMAT_R8G8B8A8_SRGB ||
           format == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}

VkSurfaceFormatKHR chooseSurfaceFormat(std::span<const VkSurfaceFormatKHR> formats) {
    if (formats.empty()) throw std::runtime_error("The window has no Vulkan surface formats");
    if (formats.size() == 1 && formats.front().format == VK_FORMAT_UNDEFINED) {
        return {VK_FORMAT_B8G8R8A8_SRGB, formats.front().colorSpace};
    }
    const auto srgb = std::ranges::find_if(formats, [](const auto& format) {
        return isSrgb(format.format) && format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    });
    if (srgb != formats.end()) return *srgb;
    const auto standard = std::ranges::find_if(formats, [](const auto& format) {
        return format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    });
    return standard == formats.end() ? formats.front() : *standard;
}

float srgbToLinear(float channel) {
    return channel <= 0.04045F ? channel / 12.92F
                               : std::pow((channel + 0.055F) / 1.055F, 2.4F);
}

float linearToSrgb(float channel) {
    return channel <= 0.0031308F ? 12.92F * channel
                                 : 1.055F * std::pow(channel, 1.0F / 2.4F) - 0.055F;
}

struct Buffer {
    explicit Buffer(VkDevice owner) : device(owner) {}
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;

    ~Buffer() {
        if (handle) vkDestroyBuffer(device, handle, nullptr);
        if (memory) vkFreeMemory(device, memory, nullptr);
    }

    VkDevice device;
    VkBuffer handle{};
    VkDeviceMemory memory{};
};

class ShaderModule {
public:
    ShaderModule(VkDevice device, std::span<const std::uint32_t> code) : device_(device) {
        auto info = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        info.codeSize = code.size_bytes();
        info.pCode = code.data();
        check(vkCreateShaderModule(device_, &info, nullptr, &handle_), "Creating Vulkan shader");
    }

    ShaderModule(const ShaderModule&) = delete;
    ShaderModule& operator=(const ShaderModule&) = delete;

    ~ShaderModule() { vkDestroyShaderModule(device_, handle_, nullptr); }

    VkShaderModule get() const { return handle_; }

private:
    VkDevice device_;
    VkShaderModule handle_{};
};

struct InFlightFrame {
    VkCommandBuffer commands{};
    VkSemaphore imageAvailable{};
    VkFence fence{};
};

struct SwapchainImage {
    VkImageView colorView{};
    VkImage depth{};
    VkDeviceMemory depthMemory{};
    VkImageView depthView{};
    VkFramebuffer framebuffer{};
    VkSemaphore readyToPresent{};
};

} // namespace

struct Renderer::Impl {
    explicit Impl(GLFWwindow* target) : window(target) {}
    ~Impl();

    void initialize(const Mesh& source, bool validation);
    bool draw(const Frame& frame);
    bool needsRedraw() const { return swapchainDirty; }

private:
    void createInstance(bool validation);
    void createDevice();
    void createCommandResources();
    void uploadMesh(const Mesh& source);
    void createBuffer(Buffer& target, VkDeviceSize bytes, VkBufferUsageFlags usage,
                      VkMemoryPropertyFlags properties) const;

    bool rebuildSwapchain(int framebufferWidth, int framebufferHeight);
    void destroySwapchain();
    void createRenderPass(VkFormat colorFormat);
    VkPipeline createPipeline(bool water) const;
    void createTargets(std::span<const VkImage> images, VkFormat colorFormat);
    void createDepthImage(SwapchainImage& image) const;
    VkImageView createImageView(VkImage image, VkFormat format, VkImageAspectFlags aspect) const;
    std::uint32_t memoryType(std::uint32_t allowed, VkMemoryPropertyFlags flags) const;
    void record(VkCommandBuffer commands, VkFramebuffer framebuffer, const Frame& frame) const;

    GLFWwindow* window;
    VkInstance instance{};
    VkDebugUtilsMessengerEXT debugMessenger{};
    VkSurfaceKHR surface{};
    VkPhysicalDevice physicalDevice{};
    VkPhysicalDeviceMemoryProperties memoryProperties{};
    VkDevice device{};
    VkQueue graphics{};
    VkQueue present{};
    QueueFamilies queues{};
    VkFormat depthFormat{VK_FORMAT_UNDEFINED};

    VkCommandPool commandPool{};
    std::array<InFlightFrame, framesInFlight> frames{};
    std::size_t currentFrame{};
    std::unique_ptr<Buffer> mesh;
    VkDeviceSize indexOffset{};
    std::uint32_t indexCount{};

    VkSwapchainKHR swapchain{};
    VkExtent2D extent{};
    std::vector<SwapchainImage> targets;
    VkRenderPass renderPass{};
    VkPipelineLayout pipelineLayout{};
    VkPipeline pipeline{};
    VkPipeline waterPipeline{};
    VkClearValue clearColor{};
    VkClearValue underwaterClearColor{};
    bool srgbAttachment{};
    int width{};
    int height{};
    bool swapchainDirty{true};
};

Renderer::Impl::~Impl() {
    if (device) {
        vkDeviceWaitIdle(device);
        destroySwapchain();
        mesh.reset();
        for (const auto& frame : frames) {
            if (frame.fence) vkDestroyFence(device, frame.fence, nullptr);
            if (frame.imageAvailable) vkDestroySemaphore(device, frame.imageAvailable, nullptr);
        }
        if (commandPool) vkDestroyCommandPool(device, commandPool, nullptr);
        if (pipelineLayout) vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
        vkDestroyDevice(device, nullptr);
    }
    if (surface) vkDestroySurfaceKHR(instance, surface, nullptr);
    if (debugMessenger) {
        const auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
        if (destroy) destroy(instance, debugMessenger, nullptr);
    }
    if (instance) vkDestroyInstance(instance, nullptr);
}

void Renderer::Impl::initialize(const Mesh& source, bool validation) {
    if (!glfwVulkanSupported()) {
        throw std::runtime_error("GLFW cannot find a Vulkan loader and a compatible Vulkan driver");
    }
    createInstance(validation);
    check(glfwCreateWindowSurface(instance, window, nullptr, &surface),
          "Creating Vulkan window surface");
    createDevice();
    createCommandResources();
    uploadMesh(source);

    const VkPushConstantRange push{
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Frame)};
    auto layout = vkInfo<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &push;
    check(vkCreatePipelineLayout(device, &layout, nullptr, &pipelineLayout),
          "Creating Vulkan pipeline layout");
}

void Renderer::Impl::createInstance(bool validation) {
    std::uint32_t extensionCount = 0;
    const char** required = glfwGetRequiredInstanceExtensions(&extensionCount);
    if (!required || extensionCount == 0) {
        throw std::runtime_error("GLFW cannot identify the Vulkan window-system extensions");
    }
    std::vector<const char*> extensions(required, required + extensionCount);
    const char* validationLayer = "VK_LAYER_KHRONOS_validation";
    auto debugInfo = vkInfo<VkDebugUtilsMessengerCreateInfoEXT>(
        VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT);
    if (validation) {
        const auto layers = enumerate<VkLayerProperties>(
            vkEnumerateInstanceLayerProperties, "Listing Vulkan validation layers");
        const bool available = std::ranges::any_of(layers, [&](const auto& layer) {
            return std::strcmp(layer.layerName, validationLayer) == 0;
        });
        if (!available) {
            throw std::runtime_error("Vulkan validation requested but VK_LAYER_KHRONOS_validation is missing");
        }
        extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        debugInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                                    VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        debugInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                                VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                                VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        debugInfo.pfnUserCallback = validationMessage;
    }

    auto app = vkInfo<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
    app.pApplicationName = "Harbor seafloor";
    app.apiVersion = VK_API_VERSION_1_0;
    auto info = vkInfo<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
    info.pApplicationInfo = &app;
    info.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();
    if (validation) {
        info.enabledLayerCount = 1;
        info.ppEnabledLayerNames = &validationLayer;
        info.pNext = &debugInfo;
    }
    check(vkCreateInstance(&info, nullptr, &instance), "Creating Vulkan instance");
    if (validation) {
        const auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
        if (!create) throw std::runtime_error("Vulkan debug utils extension did not load");
        check(create(instance, &debugInfo, nullptr, &debugMessenger), "Registering Vulkan validation callback");
    }
}

void Renderer::Impl::createDevice() {
    const auto devices = enumerate<VkPhysicalDevice>(
        [&](auto* count, VkPhysicalDevice* entries) {
            return vkEnumeratePhysicalDevices(instance, count, entries);
        }, "Listing Vulkan devices");
    int best = -1;
    for (const auto candidate : devices) {
        const auto extensions = enumerate<VkExtensionProperties>(
            [&](auto* count, VkExtensionProperties* entries) {
                return vkEnumerateDeviceExtensionProperties(candidate, nullptr, count, entries);
            }, "Listing Vulkan device extensions");
        const bool swapchainAvailable = std::ranges::any_of(extensions, [](const auto& ext) {
            return std::strcmp(ext.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0;
        });
        if (!swapchainAvailable) continue;
        const auto families = findQueues(candidate, surface);
        const auto depth = findDepthFormat(candidate);
        if (!families || depth == VK_FORMAT_UNDEFINED || surfaceFormats(candidate, surface).empty()) {
            continue;
        }
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(candidate, &properties);
        int score = (families->graphics == families->present) ? 1 : 0;
        if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score += 4;
        if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) score += 2;
        if (score > best) {
            best = score;
            physicalDevice = candidate;
            queues = *families;
            depthFormat = depth;
        }
    }
    if (!physicalDevice) throw std::runtime_error("No Vulkan device can render and present to this window");

    const float priority = 1.0F;
    std::array<VkDeviceQueueCreateInfo, 2> queueInfo{};
    const std::array families{queues.graphics, queues.present};
    const std::uint32_t queueCount = queues.graphics == queues.present ? 1U : 2U;
    for (std::uint32_t i = 0; i < queueCount; ++i) {
        auto& entry = queueInfo[i];
        entry.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        entry.queueFamilyIndex = families[i];
        entry.queueCount = 1;
        entry.pQueuePriorities = &priority;
    }

    const char* swapchainExtension = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    auto info = vkInfo<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    info.queueCreateInfoCount = queueCount;
    info.pQueueCreateInfos = queueInfo.data();
    info.enabledExtensionCount = 1;
    info.ppEnabledExtensionNames = &swapchainExtension;
    check(vkCreateDevice(physicalDevice, &info, nullptr, &device), "Creating Vulkan device");
    vkGetDeviceQueue(device, queues.graphics, 0, &graphics);
    vkGetDeviceQueue(device, queues.present, 0, &present);
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memoryProperties);
}

void Renderer::Impl::createCommandResources() {
    auto pool = vkInfo<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = queues.graphics;
    check(vkCreateCommandPool(device, &pool, nullptr, &commandPool), "Creating Vulkan command pool");

    auto allocate = vkInfo<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    allocate.commandPool = commandPool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = static_cast<std::uint32_t>(frames.size());
    std::array<VkCommandBuffer, framesInFlight> commands{};
    check(vkAllocateCommandBuffers(device, &allocate, commands.data()), "Allocating Vulkan command buffers");

    const auto semaphore = vkInfo<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
    auto fence = vkInfo<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
    fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        auto& frame = frames[i];
        frame.commands = commands[i];
        check(vkCreateSemaphore(device, &semaphore, nullptr, &frame.imageAvailable),
              "Creating Vulkan image acquisition semaphore");
        check(vkCreateFence(device, &fence, nullptr, &frame.fence), "Creating Vulkan frame fence");
    }
}

std::uint32_t Renderer::Impl::memoryType(std::uint32_t allowed, VkMemoryPropertyFlags flags) const {
    for (std::uint32_t i = 0; i < memoryProperties.memoryTypeCount; ++i) {
        if ((allowed & (1U << i)) && (memoryProperties.memoryTypes[i].propertyFlags & flags) == flags) {
            return i;
        }
    }
    throw std::runtime_error("No compatible Vulkan memory type for terrain or depth attachment");
}

void Renderer::Impl::createBuffer(Buffer& target, VkDeviceSize bytes, VkBufferUsageFlags usage,
                                  VkMemoryPropertyFlags properties) const {
    auto info = vkInfo<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    info.size = bytes;
    info.usage = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(vkCreateBuffer(device, &info, nullptr, &target.handle), "Creating Vulkan buffer");
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device, target.handle, &requirements);
    auto allocate = vkInfo<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = memoryType(requirements.memoryTypeBits, properties);
    check(vkAllocateMemory(device, &allocate, nullptr, &target.memory), "Allocating Vulkan buffer memory");
    check(vkBindBufferMemory(device, target.handle, target.memory, 0), "Binding Vulkan buffer memory");
}

void Renderer::Impl::uploadMesh(const Mesh& source) {
    if (source.vertices.empty() || source.indices.empty() ||
        source.indices.size() > std::numeric_limits<std::uint32_t>::max()) {
        throw std::runtime_error("The terrain mesh has an invalid size for indexed Vulkan drawing");
    }
    indexCount = static_cast<std::uint32_t>(source.indices.size());
    const std::size_t vertexBytes = std::span(source.vertices).size_bytes();
    const std::size_t indexBytes = std::span(source.indices).size_bytes();
    indexOffset = vertexBytes;
    const VkDeviceSize total = indexOffset + indexBytes;

    Buffer staging(device);
    createBuffer(staging, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    void* mapped = nullptr;
    check(vkMapMemory(device, staging.memory, 0, total, 0, &mapped), "Mapping Vulkan staging memory");
    std::memcpy(mapped, source.vertices.data(), vertexBytes);
    std::memcpy(static_cast<std::byte*>(mapped) + vertexBytes, source.indices.data(), indexBytes);
    vkUnmapMemory(device, staging.memory);

    mesh = std::make_unique<Buffer>(device);
    createBuffer(*mesh, total, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    const auto commands = frames.front().commands;
    auto begin = vkInfo<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(commands, &begin), "Beginning Vulkan terrain upload");
    const VkBufferCopy copy{0, 0, total};
    vkCmdCopyBuffer(commands, staging.handle, mesh->handle, 1, &copy);

    auto barrier = vkInfo<VkBufferMemoryBarrier>(VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer = mesh->handle;
    barrier.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
                         0, 0, nullptr, 1, &barrier, 0, nullptr);
    check(vkEndCommandBuffer(commands), "Ending Vulkan terrain upload");
    auto submit = vkInfo<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &commands;
    check(vkQueueSubmit(graphics, 1, &submit, VK_NULL_HANDLE), "Submitting Vulkan terrain upload");
    check(vkQueueWaitIdle(graphics), "Waiting for Vulkan terrain upload");
}

bool Renderer::Impl::rebuildSwapchain(int framebufferWidth, int framebufferHeight) {
    VkSurfaceCapabilitiesKHR capabilities{};
    check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice, surface, &capabilities),
          "Querying Vulkan surface capabilities");
    if (!(capabilities.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        throw std::runtime_error("The Vulkan swapchain does not support color attachments");
    }

    auto nextExtent = capabilities.currentExtent;
    if (nextExtent.width == variableExtent) {
        nextExtent.width = std::clamp(static_cast<std::uint32_t>(framebufferWidth),
                                     capabilities.minImageExtent.width, capabilities.maxImageExtent.width);
        nextExtent.height = std::clamp(static_cast<std::uint32_t>(framebufferHeight),
                                      capabilities.minImageExtent.height, capabilities.maxImageExtent.height);
    }
    if (nextExtent.width == 0 || nextExtent.height == 0) return false;

    if (swapchain) {
        check(vkDeviceWaitIdle(device), "Waiting for Vulkan before resizing");
        destroySwapchain();
    }
    extent = nextExtent;
    const auto format = chooseSurfaceFormat(surfaceFormats(physicalDevice, surface));
    srgbAttachment = isSrgb(format.format);
    clearColor.color.float32[0] = 0.055F;
    clearColor.color.float32[1] = 0.091F;
    clearColor.color.float32[2] = 0.134F;
    clearColor.color.float32[3] = 1.0F;
    underwaterClearColor.color.float32[3] = 1.0F;
    for (std::size_t i = 0; i < underwaterHaze.size(); ++i) {
        if (srgbAttachment) {
            clearColor.color.float32[i] = srgbToLinear(clearColor.color.float32[i]);
        }
        underwaterClearColor.color.float32[i] = srgbAttachment ? underwaterHaze[i] : linearToSrgb(underwaterHaze[i]);
    }

    std::uint32_t imageCount = capabilities.minImageCount + 1;
    if (capabilities.maxImageCount > 0) imageCount = std::min(imageCount, capabilities.maxImageCount);
    const std::array families{queues.graphics, queues.present};
    auto info = vkInfo<VkSwapchainCreateInfoKHR>(VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR);
    info.surface = surface;
    info.minImageCount = imageCount;
    info.imageFormat = format.format;
    info.imageColorSpace = format.colorSpace;
    info.imageExtent = extent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (queues.graphics != queues.present) {
        info.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
        info.queueFamilyIndexCount = static_cast<std::uint32_t>(families.size());
        info.pQueueFamilyIndices = families.data();
    }
    info.preTransform = capabilities.currentTransform;
    for (const auto alpha : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
                             VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                             VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR}) {
        if (capabilities.supportedCompositeAlpha & alpha) {
            info.compositeAlpha = alpha;
            break;
        }
    }
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    info.clipped = VK_TRUE;
    const VkResult created = vkCreateSwapchainKHR(device, &info, nullptr, &swapchain);
    if (created == VK_ERROR_OUT_OF_DATE_KHR) return false;
    check(created, "Creating Vulkan swapchain");

    createRenderPass(format.format);
    pipeline = createPipeline(false);
    waterPipeline = createPipeline(true);
    const auto images = enumerate<VkImage>([&](auto* count, VkImage* entries) {
        return vkGetSwapchainImagesKHR(device, swapchain, count, entries);
    }, "Listing Vulkan swapchain images");
    createTargets(images, format.format);

    width = framebufferWidth;
    height = framebufferHeight;
    swapchainDirty = false;
    return true;
}

void Renderer::Impl::destroySwapchain() {
    for (const auto& image : targets) {
        if (image.framebuffer) vkDestroyFramebuffer(device, image.framebuffer, nullptr);
        if (image.colorView) vkDestroyImageView(device, image.colorView, nullptr);
        if (image.depthView) vkDestroyImageView(device, image.depthView, nullptr);
        if (image.depth) vkDestroyImage(device, image.depth, nullptr);
        if (image.depthMemory) vkFreeMemory(device, image.depthMemory, nullptr);
        if (image.readyToPresent) vkDestroySemaphore(device, image.readyToPresent, nullptr);
    }
    targets.clear();
    if (waterPipeline) vkDestroyPipeline(device, waterPipeline, nullptr);
    if (pipeline) vkDestroyPipeline(device, pipeline, nullptr);
    if (renderPass) vkDestroyRenderPass(device, renderPass, nullptr);
    if (swapchain) vkDestroySwapchainKHR(device, swapchain, nullptr);
    waterPipeline = VK_NULL_HANDLE;
    pipeline = VK_NULL_HANDLE;
    renderPass = VK_NULL_HANDLE;
    swapchain = VK_NULL_HANDLE;
}

void Renderer::Impl::createRenderPass(VkFormat colorFormat) {
    std::array<VkAttachmentDescription, 2> attachments{};
    auto& color = attachments[0];
    color.format = colorFormat;
    color.samples = VK_SAMPLE_COUNT_1_BIT;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    auto& depth = attachments[1];
    depth.format = depthFormat;
    depth.samples = VK_SAMPLE_COUNT_1_BIT;
    depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    depth.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    depth.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    const VkAttachmentReference colorReference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkAttachmentReference depthReference{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorReference;
    subpass.pDepthStencilAttachment = &depthReference;

    VkSubpassDependency dependency{};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0;
    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                              VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                              VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dependency.dstStageMask = dependency.srcStageMask;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

    auto info = vkInfo<VkRenderPassCreateInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
    info.attachmentCount = static_cast<std::uint32_t>(attachments.size());
    info.pAttachments = attachments.data();
    info.subpassCount = 1;
    info.pSubpasses = &subpass;
    info.dependencyCount = 1;
    info.pDependencies = &dependency;
    check(vkCreateRenderPass(device, &info, nullptr, &renderPass), "Creating Vulkan render pass");
}

VkPipeline Renderer::Impl::createPipeline(bool water) const {
    const ShaderModule vertex(device, water ? std::span<const std::uint32_t>(shaders::water_vert)
                                             : std::span<const std::uint32_t>(shaders::terrain_vert));
    const ShaderModule fragment(device, water ? std::span<const std::uint32_t>(shaders::water_frag)
                                               : std::span<const std::uint32_t>(shaders::terrain_frag));
    const std::uint32_t srgb = srgbAttachment ? 1 : 0;
    const VkSpecializationMapEntry specializationEntry{0, 0, sizeof(srgb)};
    const VkSpecializationInfo specialization{1, &specializationEntry, sizeof(srgb), &srgb};
    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertex.get();
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragment.get();
    stages[1].pName = "main";
    stages[1].pSpecializationInfo = &specialization;

    const VkVertexInputBindingDescription binding{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    const std::array<VkVertexInputAttributeDescription, 3> attributes{{
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, x)},
        {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, nx)},
        {2, 0, VK_FORMAT_R32_SFLOAT, offsetof(Vertex, material)},
    }};
    auto input = vkInfo<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    if (!water) {
        input.vertexBindingDescriptionCount = 1;
        input.pVertexBindingDescriptions = &binding;
        input.vertexAttributeDescriptionCount = static_cast<std::uint32_t>(attributes.size());
        input.pVertexAttributeDescriptions = attributes.data();
    }
    auto assembly = vkInfo<VkPipelineInputAssemblyStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    auto viewport = vkInfo<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;

    auto raster = vkInfo<VkPipelineRasterizationStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0F;

    auto sampling = vkInfo<VkPipelineMultisampleStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    sampling.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    auto depth = vkInfo<VkPipelineDepthStencilStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
    depth.depthTestEnable = VK_TRUE;
    depth.depthWriteEnable = water ? VK_FALSE : VK_TRUE;
    depth.depthCompareOp = VK_COMPARE_OP_LESS;

    VkPipelineColorBlendAttachmentState writeMask{};
    writeMask.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                               VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    auto blend = vkInfo<VkPipelineColorBlendStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    blend.attachmentCount = 1;
    blend.pAttachments = &writeMask;

    constexpr std::array states{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    auto dynamic = vkInfo<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
    dynamic.dynamicStateCount = static_cast<std::uint32_t>(states.size());
    dynamic.pDynamicStates = states.data();

    auto info = vkInfo<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    info.stageCount = static_cast<std::uint32_t>(stages.size());
    info.pStages = stages.data();
    info.pVertexInputState = &input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &sampling;
    info.pDepthStencilState = &depth;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = pipelineLayout;
    info.renderPass = renderPass;
    VkPipeline result{};
    check(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &result),
          water ? "Creating Vulkan water pipeline" : "Creating Vulkan terrain pipeline");
    return result;
}

void Renderer::Impl::createTargets(std::span<const VkImage> images, VkFormat colorFormat) {
    targets.resize(images.size());
    const auto semaphore = vkInfo<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
    for (std::size_t i = 0; i < images.size(); ++i) {
        auto& target = targets[i];
        target.colorView = createImageView(images[i], colorFormat, VK_IMAGE_ASPECT_COLOR_BIT);
        createDepthImage(target);
        check(vkCreateSemaphore(device, &semaphore, nullptr, &target.readyToPresent),
              "Creating Vulkan presentation semaphore");
        const std::array attachments{target.colorView, target.depthView};
        auto info = vkInfo<VkFramebufferCreateInfo>(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
        info.renderPass = renderPass;
        info.attachmentCount = static_cast<std::uint32_t>(attachments.size());
        info.pAttachments = attachments.data();
        info.width = extent.width;
        info.height = extent.height;
        info.layers = 1;
        check(vkCreateFramebuffer(device, &info, nullptr, &target.framebuffer), "Creating Vulkan framebuffer");
    }
}

void Renderer::Impl::createDepthImage(SwapchainImage& image) const {
    auto info = vkInfo<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = depthFormat;
    info.extent = {extent.width, extent.height, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    check(vkCreateImage(device, &info, nullptr, &image.depth), "Creating Vulkan depth image");
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(device, image.depth, &requirements);
    auto allocate = vkInfo<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(vkAllocateMemory(device, &allocate, nullptr, &image.depthMemory), "Allocating Vulkan depth memory");
    check(vkBindImageMemory(device, image.depth, image.depthMemory, 0), "Binding Vulkan depth memory");
    image.depthView = createImageView(image.depth, depthFormat, VK_IMAGE_ASPECT_DEPTH_BIT);
}

VkImageView Renderer::Impl::createImageView(VkImage image, VkFormat format, VkImageAspectFlags aspect) const {
    auto info = vkInfo<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    info.image = image;
    info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    info.format = format;
    info.subresourceRange.aspectMask = aspect;
    info.subresourceRange.levelCount = 1;
    info.subresourceRange.layerCount = 1;
    VkImageView view{};
    check(vkCreateImageView(device, &info, nullptr, &view), "Creating Vulkan image view");
    return view;
}

void Renderer::Impl::record(VkCommandBuffer commands, VkFramebuffer framebuffer, const Frame& frame) const {
    check(vkResetCommandBuffer(commands, 0), "Resetting Vulkan frame commands");
    auto begin = vkInfo<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(commands, &begin), "Beginning Vulkan frame");

    const VkRect2D area{{0, 0}, extent};
    const bool underwater = frame.style == TerrainStyle::underwater;
    std::array<VkClearValue, 2> clear{underwater ? underwaterClearColor : clearColor, {}};
    clear[1].depthStencil = {1.0F, 0};
    auto pass = vkInfo<VkRenderPassBeginInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
    pass.renderPass = renderPass;
    pass.framebuffer = framebuffer;
    pass.renderArea = area;
    pass.clearValueCount = static_cast<std::uint32_t>(clear.size());
    pass.pClearValues = clear.data();
    vkCmdBeginRenderPass(commands, &pass, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);

    const VkViewport viewport{0, 0, static_cast<float>(extent.width), static_cast<float>(extent.height), 0, 1};
    vkCmdSetViewport(commands, 0, 1, &viewport);
    vkCmdSetScissor(commands, 0, 1, &area);
    const VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(commands, 0, 1, &mesh->handle, &offset);
    vkCmdBindIndexBuffer(commands, mesh->handle, indexOffset, VK_INDEX_TYPE_UINT32);
    vkCmdPushConstants(commands, pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(Frame), &frame);
    vkCmdDrawIndexed(commands, indexCount, 1, 0, 0, 0);
    if (underwater && frame.eye[1] < 0.0F) {
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, waterPipeline);
        vkCmdDraw(commands, 6, 1, 0, 0);
    }

    vkCmdEndRenderPass(commands);
    check(vkEndCommandBuffer(commands), "Ending Vulkan frame");
}

bool Renderer::Impl::draw(const Frame& frameData) {
    int framebufferWidth = 0;
    int framebufferHeight = 0;
    glfwGetFramebufferSize(window, &framebufferWidth, &framebufferHeight);
    if (framebufferWidth <= 0 || framebufferHeight <= 0) return false;
    if (swapchainDirty || framebufferWidth != width || framebufferHeight != height) {
        if (!rebuildSwapchain(framebufferWidth, framebufferHeight)) return false;
    }

    const auto& frame = frames[currentFrame];
    check(vkWaitForFences(device, 1, &frame.fence, VK_TRUE, noTimeout), "Waiting for Vulkan frame");
    std::uint32_t imageIndex = 0;
    const VkResult acquired = vkAcquireNextImageKHR(device, swapchain, noTimeout, frame.imageAvailable,
                                                    VK_NULL_HANDLE, &imageIndex);
    if (acquired == VK_ERROR_OUT_OF_DATE_KHR) {
        swapchainDirty = true;
        return false;
    }
    if (acquired != VK_SUBOPTIMAL_KHR) check(acquired, "Acquiring Vulkan swapchain image");

    // Acquisition gates reuse of this image's depth buffer and presentation semaphore.
    const auto& target = targets[imageIndex];
    record(frame.commands, target.framebuffer, frameData);
    check(vkResetFences(device, 1, &frame.fence), "Resetting Vulkan frame fence");
    const VkPipelineStageFlags waitStages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    auto submit = vkInfo<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &frame.imageAvailable;
    submit.pWaitDstStageMask = &waitStages;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &frame.commands;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &target.readyToPresent;
    check(vkQueueSubmit(graphics, 1, &submit, frame.fence), "Submitting Vulkan frame");

    auto display = vkInfo<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
    display.waitSemaphoreCount = 1;
    display.pWaitSemaphores = &target.readyToPresent;
    display.swapchainCount = 1;
    display.pSwapchains = &swapchain;
    display.pImageIndices = &imageIndex;
    const VkResult presented = vkQueuePresentKHR(present, &display);
    if (presented != VK_ERROR_OUT_OF_DATE_KHR && presented != VK_SUBOPTIMAL_KHR) {
        check(presented, "Presenting Vulkan frame");
    }
    swapchainDirty = acquired == VK_SUBOPTIMAL_KHR || presented == VK_SUBOPTIMAL_KHR ||
                     presented == VK_ERROR_OUT_OF_DATE_KHR;
    currentFrame = (currentFrame + 1) % frames.size();
    return true;
}

Renderer::Renderer(GLFWwindow* window, const Mesh& mesh, bool validation)
    : impl_(std::make_unique<Impl>(window)) {
    impl_->initialize(mesh, validation);
}

Renderer::~Renderer() = default;

bool Renderer::draw(const Frame& frame) { return impl_->draw(frame); }
bool Renderer::needsRedraw() const { return impl_->needsRedraw(); }

} // namespace harbor
