#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

// Unity's graphics headers expect the Direct3D, DXGI and Vulkan types to be declared already.
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi.h>
#include <vulkan/vulkan.h>

#include "Dlss.h"
#include "IUnityGraphics.h"
#include "IUnityGraphicsD3D11.h"
#include "IUnityGraphicsD3D12.h"
#include "IUnityGraphicsVulkan.h"
#include "IUnityInterface.h"
#include "IUnityLog.h"
#include "VulkanSetup.h"

namespace
{
    // Frames that the main thread may prepare before the render thread has evaluated the oldest of them.
    constexpr int FrameSlots = 8;

    enum class Stage : int32_t
    {
        Pending = 0,
        Ready = 1,
        Failed = -1,
    };

    enum Event
    {
        CreateEvent = 0,
        EvaluateEvent = 1,
        EndFrameEvent = 2,
        DestroyEvent = 3,
    };

    // Shared with C# as DlssLogLevel.
    enum LogLevel : int32_t
    {
        LogOff = 0,
        LogWarnings = 1,
        LogInformation = 2,
        LogVerbose = 3,
    };

    // Shared with C# as DlssNative.Status, field for field.
    struct Status
    {
        Stage stage = Stage::Pending;
        int32_t configureResult = dlss::NotRun;
        int32_t evaluateResult = dlss::NotRun;
        uint32_t renderWidth = 0;
        uint32_t renderHeight = 0;
        uint32_t evaluations = 0;
        uint64_t videoMemory = 0;
    };

    struct Context;

    // The data of an evaluate event. The main thread fills a slot each frame and the render thread reads it when it
    // reaches that frame's commands.
    struct FrameSlot
    {
        Context* context;
        dlss::Frame frame;
    };

    // The main thread writes the options and frame slots and reads the status. The render thread does the opposite.
    struct Context
    {
        std::mutex mutex;
        Status status;
        dlss::Options options{};
        uint32_t viewport = 0;
        FrameSlot slots[FrameSlots]{};
    };

    IUnityInterfaces* interfaces;
    IUnityGraphics* graphics;
    IUnityLog* unityLog;
    IUnityGraphicsD3D11* d3d11;
    IUnityGraphicsD3D12v8* d3d12;
    IUnityGraphicsVulkanV2* vulkan;
    UnityGfxRenderer renderer = kUnityGfxRendererNull;

    // On Vulkan, Streamline needs a view of each texture. The plugin makes new views every frame and destroys them once
    // the GPU has finished that frame. It can't keep one view for each image handle, because Unity can destroy a
    // texture and then create another one with the same handle. Used on the render thread only.
    struct RetiredView
    {
        VkImageView view;
        unsigned long long frame;
    };

    VkDevice vulkanDevice;
    PFN_vkCreateImageView createImageView;
    PFN_vkDestroyImageView destroyImageView;
    std::vector<RetiredView> retiredViews;

    std::mutex sessionMutex;
    dlss::Session session;
    uint32_t applicationId;
    std::string projectId;
    std::string engineVersion;
    std::wstring runtimeDirectory;
    std::atomic<int32_t> logLevel{LogWarnings};
    std::atomic<uint32_t> nextViewport{1};

    // Streamline may call this from its own threads. Unity's log accepts messages from any thread.
    void OnLog(int32_t type, const char* message)
    {
        // Streamline reports every plugin, hook and model that it loads as information.
        bool information = type == 0;
        if (unityLog == nullptr || (information && logLevel < LogInformation))
            return;

        std::string text = std::string("[DLSS] ") + message;
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
            text.pop_back();
        UnityLogType unityType = type == 2 ? kUnityLogTypeError : type == 1 ? kUnityLogTypeWarning : kUnityLogTypeLog;
        unityLog->Log(unityType, text.c_str(), "", 0);
    }

    void DestroyRetiredViews(unsigned long long safeFrame, bool all)
    {
        std::erase_if(retiredViews, [&](const RetiredView& retired) {
            if (!all && retired.frame > safeFrame)
                return false;
            destroyImageView(vulkanDevice, retired.view, nullptr);
            return true;
        });
    }

    void SetUpVulkan()
    {
        vulkan = UNITY_GET_INTERFACE(interfaces, IUnityGraphicsVulkanV2);
        if (vulkan == nullptr)
            return;

        UnityVulkanInstance instance = vulkan->Instance();
        auto getDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
            instance.getInstanceProcAddr(instance.instance, "vkGetDeviceProcAddr"));
        vulkanDevice = instance.device;
        createImageView = reinterpret_cast<PFN_vkCreateImageView>(getDeviceProcAddr(vulkanDevice, "vkCreateImageView"));
        destroyImageView = reinterpret_cast<PFN_vkDestroyImageView>(getDeviceProcAddr(vulkanDevice, "vkDestroyImageView"));

        // DLSS runs compute shaders, which can't run inside a render pass. It also binds its own pipeline and
        // descriptors, so Unity has to restore its own state afterwards.
        UnityVulkanPluginEventConfig config{};
        config.renderPassPrecondition = kUnityVulkanRenderPass_EnsureOutside;
        config.graphicsQueueAccess = kUnityVulkanGraphicsQueueAccess_DontCare;
        config.flags = kUnityVulkanEventConfigFlag_EnsurePreviousFrameSubmission
            | kUnityVulkanEventConfigFlag_ModifiesCommandBuffersState;
        vulkan->ConfigureEvent(EvaluateEvent, &config);
    }

    void SetUpD3D12()
    {
        // Version 8 is the first that lets a plugin ask Unity for a resource state.
        d3d12 = UNITY_GET_INTERFACE(interfaces, IUnityGraphicsD3D12v8);
        if (d3d12 == nullptr)
            return;

        // DLSS binds its own descriptor heaps and pipeline, so Unity has to restore its own state afterwards.
        UnityD3D12PluginEventConfig config{};
        config.graphicsQueueAccess = kUnityD3D12GraphicsQueueAccess_DontCare;
        config.flags = kUnityD3D12EventConfigFlag_ModifiesCommandBuffersState;
        config.ensureActiveRenderTextureIsBound = false;
        d3d12->ConfigureEvent(EvaluateEvent, &config);
    }

    void UNITY_INTERFACE_API OnGraphicsDeviceEvent(UnityGfxDeviceEventType type)
    {
        if (type == kUnityGfxDeviceEventInitialize)
        {
            renderer = graphics->GetRenderer();
            d3d11 = nullptr;
            d3d12 = nullptr;
            vulkan = nullptr;
            if (renderer == kUnityGfxRendererD3D11)
                d3d11 = UNITY_GET_INTERFACE(interfaces, IUnityGraphicsD3D11);
            if (renderer == kUnityGfxRendererD3D12)
                SetUpD3D12();
            if (renderer == kUnityGfxRendererVulkan)
                SetUpVulkan();
        }
        else if (type == kUnityGfxDeviceEventShutdown)
        {
            // Streamline must shut down before the device is destroyed.
            dlss::Stop();
            if (vulkan != nullptr)
                DestroyRetiredViews(0, true);
            std::lock_guard lock(sessionMutex);
            session = dlss::Session{};
            renderer = kUnityGfxRendererNull;
            d3d11 = nullptr;
            d3d12 = nullptr;
            vulkan = nullptr;
        }
    }

    // Starts Streamline on Unity's device at the first use, so that a game which never selects DLSS never loads it.
    dlss::Session StartSession()
    {
        dlss::Session started;
        if (vulkan != nullptr && !VulkanDeviceReady())
        {
            started.initResult = dlss::ErrorVulkanDeviceNotReady;
        }
        else if (d3d11 != nullptr || d3d12 != nullptr || vulkan != nullptr)
        {
            std::string project;
            std::string version;
            std::wstring runtime;
            dlss::Application application{};
            {
                std::lock_guard lock(sessionMutex);
                project = projectId;
                version = engineVersion;
                runtime = runtimeDirectory;
                application.applicationId = applicationId;
            }
            application.projectId = project.c_str();
            application.engineVersion = version.c_str();
            application.runtimeDirectory = runtime.c_str();

            void* device = nullptr;
            dlss::GraphicsApi api = dlss::GraphicsApi::Direct3D11;
            dlss::VulkanDevice unityVulkanDevice{};
            if (d3d11 != nullptr)
                device = d3d11->GetDevice();

            if (d3d12 != nullptr)
            {
                device = d3d12->GetDevice();
                api = dlss::GraphicsApi::Direct3D12;
            }

            if (vulkan != nullptr)
            {
                UnityVulkanInstance instance = vulkan->Instance();
                unityVulkanDevice = {
                    instance.instance, instance.physicalDevice, instance.device, instance.queueFamilyIndex};
                device = &unityVulkanDevice;
                api = dlss::GraphicsApi::Vulkan;
            }

            // An sl::LogLevel: off, default or verbose.
            int32_t streamlineLevel = logLevel == LogOff ? 0 : logLevel == LogVerbose ? 2 : 1;
            started = dlss::Start(device, api, application, streamlineLevel, OnLog);
        }
        else
        {
            started.initResult = dlss::ErrorUnsupportedGraphicsApi;
        }

        std::lock_guard lock(sessionMutex);
        session = started;
        return started;
    }

    void Create(Context& context)
    {
        dlss::Session started = StartSession();
        dlss::Options options;
        {
            std::lock_guard lock(context.mutex);
            options = context.options;
        }

        int32_t result = dlss::NotRun;
        uint32_t renderWidth = 0;
        uint32_t renderHeight = 0;
        if (started.Started())
            result = dlss::Configure(context.viewport, options, &renderWidth, &renderHeight);

        std::lock_guard lock(context.mutex);
        context.status.configureResult = result;
        context.status.renderWidth = renderWidth;
        context.status.renderHeight = renderHeight;
        context.status.stage = result == dlss::Ok ? Stage::Ready : Stage::Failed;
    }

    // Asks Unity to move a texture into the layout that DLSS needs, then makes a view of it for Streamline.
    bool AccessImage(void* texture, VkImageLayout layout, VkAccessFlags access, dlss::VulkanImage& result)
    {
        UnityVulkanImage image{};
        VkImageSubresource subresource{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
        if (!vulkan->AccessTexture(texture, &subresource, layout, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, access,
                kUnityVulkanResourceAccess_PipelineBarrier, &image))
            return false;

        VkImageViewCreateInfo create{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        create.image = image.image;
        create.viewType = VK_IMAGE_VIEW_TYPE_2D;
        create.format = image.format;
        create.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView view = VK_NULL_HANDLE;
        if (createImageView(vulkanDevice, &create, nullptr, &view) != VK_SUCCESS)
            return false;

        result = {image.image, view, static_cast<uint32_t>(layout), static_cast<uint32_t>(image.format),
            image.extent.width, image.extent.height, image.usage};
        return true;
    }

    // Fills the color, depth, motion and output images and returns the command buffer to record into, or null.
    VkCommandBuffer AccessVulkanImages(const dlss::Frame& frame, dlss::VulkanImage* images)
    {
        constexpr VkImageLayout read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        constexpr VkAccessFlags readAccess = VK_ACCESS_SHADER_READ_BIT;
        bool accessed = AccessImage(frame.color, read, readAccess, images[0])
            && AccessImage(frame.depth, read, readAccess, images[1])
            && AccessImage(frame.motion, read, readAccess, images[2])
            && AccessImage(frame.output, VK_IMAGE_LAYOUT_GENERAL, readAccess | VK_ACCESS_SHADER_WRITE_BIT, images[3]);

        // Unity may record barriers into the command buffer while it gives out the textures, so the recording state is
        // read after that.
        UnityVulkanRecordingState recording{};
        bool recordingKnown = vulkan->CommandRecordingState(&recording, kUnityVulkanGraphicsQueueAccess_DontCare);
        unsigned long long frameNumber = recording.currentFrameNumber;
        if (recordingKnown)
            DestroyRetiredViews(recording.safeFrameNumber, false);
        for (int i = 0; i < 4; i++)
        {
            if (images[i].view != nullptr)
                retiredViews.push_back({static_cast<VkImageView>(images[i].view), frameNumber});
        }

        if (!accessed || !recordingKnown)
            return VK_NULL_HANDLE;
        return recording.commandBuffer;
    }

    void Evaluate(const FrameSlot& slot)
    {
        Context& context = *slot.context;
        dlss::Frame frame;
        {
            std::lock_guard lock(context.mutex);
            if (context.status.stage != Stage::Ready)
                return;
            frame = slot.frame;
        }

        void* commandList = nullptr;
        if (d3d12 != nullptr)
        {
            UnityGraphicsD3D12RecordingState recording{};
            if (!d3d12->CommandRecordingState(&recording))
                return;
            commandList = recording.commandList;

            // Unity adds the barriers to its command list and tracks the new states. DLSS returns the textures in
            // the states that it is told about here.
            frame.colorState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            frame.depthState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            frame.motionState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            frame.outputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            d3d12->RequestResourceState(static_cast<ID3D12Resource*>(frame.color), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            d3d12->RequestResourceState(static_cast<ID3D12Resource*>(frame.depth), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            d3d12->RequestResourceState(static_cast<ID3D12Resource*>(frame.motion), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            d3d12->RequestResourceState(static_cast<ID3D12Resource*>(frame.output), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }

        dlss::VulkanImage images[4]{};
        const dlss::VulkanImage* vulkanImages = nullptr;
        if (vulkan != nullptr)
        {
            commandList = AccessVulkanImages(frame, images);
            if (commandList == nullptr)
                return;
            vulkanImages = images;
        }

        int32_t result = dlss::Evaluate(context.viewport, frame, commandList, vulkanImages);
        uint64_t videoMemory = dlss::VideoMemory(context.viewport);

        std::lock_guard lock(context.mutex);
        context.status.evaluateResult = result;
        context.status.videoMemory = videoMemory;
        context.status.evaluations++;
    }

    void Destroy(Context* context)
    {
        if (context->status.stage == Stage::Ready)
            dlss::Free(context->viewport);
        delete context;
    }

    void UNITY_INTERFACE_API OnRenderEvent(int event, void* data)
    {
        switch (event)
        {
        case CreateEvent:
            Create(*static_cast<Context*>(data));
            break;
        case EvaluateEvent:
            Evaluate(*static_cast<FrameSlot*>(data));
            break;
        case EndFrameEvent:
            dlss::EndFrame();
            break;
        case DestroyEvent:
            Destroy(static_cast<Context*>(data));
            break;
        default:
            break;
        }
    }
}

extern "C"
{
    UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API UnityPluginLoad(IUnityInterfaces* unityInterfaces)
    {
        interfaces = unityInterfaces;
        graphics = UNITY_GET_INTERFACE(interfaces, IUnityGraphics);
        unityLog = UNITY_GET_INTERFACE(interfaces, IUnityLog);
        graphics->RegisterDeviceEventCallback(OnGraphicsDeviceEvent);
        InterceptVulkanInitialization(interfaces, OnLog);

        // A plugin loaded after the device was created misses the initialize event.
        OnGraphicsDeviceEvent(kUnityGfxDeviceEventInitialize);
    }

    UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API UnityPluginUnload()
    {
        graphics->UnregisterDeviceEventCallback(OnGraphicsDeviceEvent);
    }

    UNITY_INTERFACE_EXPORT int RetooledDLSS_GetRenderer()
    {
        return renderer;
    }

    // Applies when Streamline starts, which is when the first context is created.
    UNITY_INTERFACE_EXPORT void RetooledDLSS_SetApplication(uint32_t id, const char* project, const char* version)
    {
        std::lock_guard lock(sessionMutex);
        applicationId = id;
        projectId = project != nullptr ? project : "";
        engineVersion = version != nullptr ? version : "";
    }

    // Applies when Streamline starts, which is when the first context is created. The path is UTF-8.
    UNITY_INTERFACE_EXPORT void RetooledDLSS_SetRuntimeDirectory(const char* directory)
    {
        std::wstring wide;
        int length = directory != nullptr ? MultiByteToWideChar(CP_UTF8, 0, directory, -1, nullptr, 0) : 0;
        if (length > 1)
        {
            wide.resize(length);
            MultiByteToWideChar(CP_UTF8, 0, directory, -1, wide.data(), length);
            wide.resize(length - 1);
        }
        std::lock_guard lock(sessionMutex);
        runtimeDirectory = wide;
    }

    // Applies when Streamline starts, which is when the first context is created.
    UNITY_INTERFACE_EXPORT void RetooledDLSS_SetLogLevel(int level)
    {
        logLevel = level;
    }

    UNITY_INTERFACE_EXPORT void RetooledDLSS_GetSession(dlss::Session* result)
    {
        std::lock_guard lock(sessionMutex);
        *result = session;
    }

    UNITY_INTERFACE_EXPORT UnityRenderingEventAndData RetooledDLSS_GetEventFunction()
    {
        return OnRenderEvent;
    }

    // The context is freed by its destroy event on the render thread.
    UNITY_INTERFACE_EXPORT Context* RetooledDLSS_NewContext(const dlss::Options* options)
    {
        auto* context = new Context();
        context->options = *options;
        context->viewport = nextViewport++;
        for (FrameSlot& slot : context->slots)
            slot.context = context;
        return context;
    }

    UNITY_INTERFACE_EXPORT void RetooledDLSS_GetStatus(Context* context, Status* status)
    {
        std::lock_guard lock(context->mutex);
        *status = context->status;
    }

    // Stores a frame's inputs in a slot and returns the slot, which is the data of that frame's evaluate event.
    UNITY_INTERFACE_EXPORT FrameSlot* RetooledDLSS_SetFrame(Context* context, int index, const dlss::Frame* frame)
    {
        FrameSlot& slot = context->slots[static_cast<uint32_t>(index) % FrameSlots];
        std::lock_guard lock(context->mutex);
        slot.frame = *frame;
        return &slot;
    }
}
