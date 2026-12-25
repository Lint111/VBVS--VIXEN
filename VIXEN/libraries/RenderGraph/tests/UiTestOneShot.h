#pragma once

#include "Ui/VixenRmlRenderInterface.h"

#include <functional>

// Stand-in for the graph's one-shot submission point: submit, wait, run the release, free.
inline Vixen::Ui::VixenRmlRenderInterface::OneShotSubmit SubmitOneShotAndWait(VkDevice device, VkQueue queue) {
    return [device, queue](VkCommandPool pool, VkCommandBuffer commands, std::function<void()> release) {
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &commands;
        const bool ok = vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS &&
                        vkQueueWaitIdle(queue) == VK_SUCCESS;
        release();
        vkFreeCommandBuffers(device, pool, 1, &commands);
        return ok;
    };
}
