#include "VulkanSetup.h"

#include <cstring>
#include <string>

#include <windows.h>
#include <dxgi.h>
#include <vulkan/vulkan.h>

#include "IUnityGraphics.h"
#include "IUnityGraphicsVulkan.h"
#include "IUnityInterface.h"
#include "VulkanDevice.h"

namespace
{
    constexpr uint32_t NvidiaVendorId = 0x10DE;

    // XeSS registers its hook with priority 0. Unity places hooks with a higher priority nearer the driver, so this
    // hook gets the create info after XeSS's hook has changed it. It can then turn features on in the structures that
    // XeSS added, instead of adding structures that conflict with them.
    constexpr int32_t InterceptPriority = 1;

    dlss::LogFunction* logFunction;
    PFN_vkGetInstanceProcAddr loaderGetInstanceProcAddr;
    PFN_vkCreateInstance loaderCreateInstance;
    PFN_vkCreateDevice loaderCreateDevice;
    dlss::VulkanRequirements requirements;
    bool queried;
    bool hasRequirements;
    VkInstance createdInstance;
    uint32_t instanceVersion;
    bool deviceReady;

    void Warn(const std::string& message)
    {
        logFunction(1, message.c_str());
    }

    // The plugin starts Streamline to ask what DLSS needs only if the machine has an NVIDIA GPU.
    bool HasNvidiaAdapter()
    {
        IDXGIFactory1* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
            return false;

        bool found = false;
        IDXGIAdapter1* adapter = nullptr;
        for (UINT i = 0; !found && factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; i++)
        {
            DXGI_ADAPTER_DESC1 description{};
            found = SUCCEEDED(adapter->GetDesc1(&description)) && description.VendorId == NvidiaVendorId;
            adapter->Release();
        }

        factory->Release();
        return found;
    }

    VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(
        const VkInstanceCreateInfo* info, const VkAllocationCallbacks* allocator, VkInstance* instance)
    {
        // Unity creates one instance to check for Vulkan support, then the instance that it keeps. Streamline only has
        // to be asked once.
        if (!queried && HasNvidiaAdapter())
        {
            queried = true;
            int32_t result = dlss::QueryVulkanRequirements(1, logFunction, requirements);
            hasRequirements = result == dlss::Ok && !requirements.deviceExtensions.empty();
            if (result != dlss::Ok)
                Warn("can't read DLSS's Vulkan requirements: Streamline result " + std::to_string(result));
        }

        if (!hasRequirements)
            return loaderCreateInstance(info, allocator, instance);

        // Streamline calls Vulkan 1.2 and 1.3 functions, so the instance needs at least version 1.3.
        vulkan_device::InstanceInfo patched(*info, loaderGetInstanceProcAddr);
        patched.RequireVersion(VK_API_VERSION_1_3);
        std::string missing;
        if (!patched.AddExtensions(requirements.instanceExtensions, missing))
        {
            Warn("the Vulkan instance lacks " + missing + ", which DLSS needs");
            hasRequirements = false;
            return loaderCreateInstance(info, allocator, instance);
        }

        VkResult result = loaderCreateInstance(&patched.Get(), allocator, instance);
        if (result != VK_SUCCESS)
        {
            Warn("can't create the Vulkan instance with the extensions that DLSS needs");
            hasRequirements = false;
            return loaderCreateInstance(info, allocator, instance);
        }

        createdInstance = *instance;
        instanceVersion = patched.Version();
        return result;
    }

    bool IsNvidia(VkPhysicalDevice physicalDevice)
    {
        auto getProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
            loaderGetInstanceProcAddr(createdInstance, "vkGetPhysicalDeviceProperties"));
        VkPhysicalDeviceProperties properties{};
        getProperties(physicalDevice, &properties);
        return properties.vendorID == NvidiaVendorId;
    }

    // Returns the name of the first extension or feature that the device lacks, or an empty string.
    std::string AddRequirements(vulkan_device::DeviceInfo& patched)
    {
        for (const std::string& name : requirements.deviceExtensions)
        {
            if (!patched.AddExtension(name.c_str()))
                return name;
        }

        for (const auto* features : {&requirements.features12, &requirements.features13})
        {
            for (const std::string& name : *features)
            {
                if (!patched.EnableFeature(name.c_str()))
                    return name;
            }
        }

        return {};
    }

    VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* info,
        const VkAllocationCallbacks* allocator, VkDevice* device)
    {
        if (!hasRequirements || createdInstance == VK_NULL_HANDLE || !IsNvidia(physicalDevice))
            return loaderCreateDevice(physicalDevice, info, allocator, device);

        vulkan_device::DeviceInfo patched(
            *info, createdInstance, instanceVersion, physicalDevice, loaderGetInstanceProcAddr);
        std::string missing = AddRequirements(patched);
        if (!missing.empty())
        {
            Warn("the Vulkan device lacks " + missing + ", which DLSS needs");
            return loaderCreateDevice(physicalDevice, info, allocator, device);
        }

        VkResult result = loaderCreateDevice(physicalDevice, &patched.Get(), allocator, device);
        if (result != VK_SUCCESS)
        {
            Warn("can't create the Vulkan device with the extensions and features that DLSS needs: VkResult "
                + std::to_string(result));
            return loaderCreateDevice(physicalDevice, info, allocator, device);
        }

        deviceReady = true;
        return result;
    }

    VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance instance, const char* name)
    {
        if (std::strcmp(name, "vkCreateInstance") == 0)
        {
            loaderCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(loaderGetInstanceProcAddr(instance, name));
            return reinterpret_cast<PFN_vkVoidFunction>(&CreateInstance);
        }

        if (std::strcmp(name, "vkCreateDevice") == 0)
        {
            loaderCreateDevice = reinterpret_cast<PFN_vkCreateDevice>(loaderGetInstanceProcAddr(instance, name));
            return reinterpret_cast<PFN_vkVoidFunction>(&CreateDevice);
        }

        return loaderGetInstanceProcAddr(instance, name);
    }

    PFN_vkGetInstanceProcAddr UNITY_INTERFACE_API OnVulkanInitialization(
        PFN_vkGetInstanceProcAddr getInstanceProcAddr, void*)
    {
        loaderGetInstanceProcAddr = getInstanceProcAddr;
        return &GetInstanceProcAddr;
    }
}

void InterceptVulkanInitialization(IUnityInterfaces* interfaces, dlss::LogFunction* log)
{
    // Registering fails if Unity has already created its device, on any graphics API. On Vulkan, contexts then fail
    // with ErrorVulkanDeviceNotReady.
    logFunction = log;
    auto* unity = UNITY_GET_INTERFACE(interfaces, IUnityGraphicsVulkanV2);
    if (unity != nullptr)
        unity->AddInterceptInitialization(&OnVulkanInitialization, nullptr, InterceptPriority);
}

bool VulkanDeviceReady()
{
    return deviceReady;
}
