#pragma once

#include "VulkanDevice.h"

struct Image
{
    VkImage        image     = VK_NULL_HANDLE;
    VkDeviceMemory memory    = VK_NULL_HANDLE;
    VkFormat       format    = VK_FORMAT_UNDEFINED;
    VkExtent2D     extent    = {};
    uint32_t       mipLevels = 1;
    uint32_t       layers    = 1;   // 6 is a cubemap, in the order +X, -X, +Y, -Y, +Z, -Z
};

Image CreateImage(VkExtent2D extent, VkFormat format, uint32_t mipLevels, VkImageUsageFlags usage, const char* name);

// Six square layers in the order a cube image view expects. extent is the size of one face.
Image CreateCubeImage(VkExtent2D extent, VkFormat format, uint32_t mipLevels, VkImageUsageFlags usage, const char* name);
void DestroyImage(Image& image);

void TransitionImage(VkCommandBuffer commandBuffer, VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout,
                     VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                     VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess,
                     uint32_t mipLevels = VK_REMAINING_MIP_LEVELS);
