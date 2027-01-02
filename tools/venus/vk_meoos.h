/* VK_MEOOS_surface: a Vulkan surface from a MeoOS window (docs/graphics/vulkan-package.md, "Window output"). The layer in
 * the package meo-vulkan implements it (wsi.c). MIT.
 *
 * Instance extensions to enable: VK_KHR_surface, VK_EXT_headless_surface and VK_MEOOS_surface. */
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>

#define VK_MEOOS_SURFACE_EXTENSION_NAME "VK_MEOOS_surface"
#define VK_MEOOS_SURFACE_SPEC_VERSION 1
/* A private value, outside the numbers Khronos hands out to registered extensions */
#define VK_STRUCTURE_TYPE_MEOOS_SURFACE_CREATE_INFO_MEOOS ((VkStructureType)1999990000)

typedef struct VkMeoosSurfaceCreateInfoMEOOS {
    VkStructureType sType;
    const void *pNext;
    int32_t window;             /* the id of win_create() */
} VkMeoosSurfaceCreateInfoMEOOS;

/* The loader hands on no instance function that it does not know, so the window travels with a headless surface.
 * The window must be open and the program's own: else VK_ERROR_SURFACE_LOST_KHR. */
static inline VkResult vkCreateMeoosSurfaceMEOOS(VkInstance instance, int32_t window, VkSurfaceKHR *surface)
{
    PFN_vkCreateHeadlessSurfaceEXT create =
        (PFN_vkCreateHeadlessSurfaceEXT)vkGetInstanceProcAddr(instance, "vkCreateHeadlessSurfaceEXT");
    if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkMeoosSurfaceCreateInfoMEOOS window_info = {
        .sType = VK_STRUCTURE_TYPE_MEOOS_SURFACE_CREATE_INFO_MEOOS, .window = window };
    VkHeadlessSurfaceCreateInfoEXT info = {
        .sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT, .pNext = &window_info };
    return create(instance, &info, NULL, surface);
}
