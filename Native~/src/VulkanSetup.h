#pragma once

#include "Dlss.h"

struct IUnityInterfaces;

// Asks Unity to create its Vulkan instance and device through this plugin. The plugin then adds what DLSS needs to
// them. Call it from UnityPluginLoad. It only works if Unity hasn't created the device yet, so the plugin must load
// on startup. On other graphics APIs, Unity never calls the hook.
void InterceptVulkanInitialization(IUnityInterfaces* interfaces, dlss::LogFunction* log);

// Whether Unity's Vulkan device has the extensions and features that DLSS needs.
bool VulkanDeviceReady();
