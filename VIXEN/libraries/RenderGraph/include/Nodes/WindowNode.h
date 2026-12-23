#pragma once
#include "Nodes/ResizeDebouncer.h"
#include "Core/TypedNodeInstance.h"
#include "Core/NodeType.h"
#include "Data/Nodes/WindowNodeConfig.h"
#include <functional>
#include <memory>
#include <vector>
#include "OverwriteRing.h"

struct GLFWwindow;  // GLFW/glfw3.h is included in the .cpp; the header only needs the handle type.

namespace Vixen::RenderGraph {

/**
 * @brief Node type for window management
 * Type ID: 111
 */
class WindowNode;

class WindowNodeType : public TypedNodeType<WindowNodeConfig, WindowNode> {
public:
    WindowNodeType(const std::string& typeName = "Window")
        : TypedNodeType<WindowNodeConfig, WindowNode>(typeName) {}
    virtual ~WindowNodeType() = default;

};

/**
 * @brief Node instance for window creation (cross-platform via GLFW).
 *
 * Uses TypedNode<WindowNodeConfig> for auto-generated type-safe storage. GLFW provides the window,
 * the Vulkan surface (glfwCreateWindowSurface) and input on every platform, so there is no
 * platform-specific code here (GLFW uses Win32 on Windows, X11/Wayland on Linux internally).
 *
 * Parameters: width (uint32_t), height (uint32_t).
 * Outputs (from WindowNodeConfig): SURFACE (VkSurfaceKHR), WINDOW (GLFWwindow*), WIDTH, HEIGHT.
 */
class WindowNode : public TypedNode<WindowNodeConfig> {
public:
    using Base = TypedNode<WindowNodeConfig>;

    WindowNode(
        const std::string& instanceName,
        NodeType* nodeType
    );
    ~WindowNode() override = default;

    // Accessor (cross-platform GLFW handle)
    GLFWwindow* GetWindow() const { return window; }

    // State queries
    bool ShouldClose() const { return shouldClose; }
    bool IsResizing() const { return isResizing; }
    bool WasResized() const { return wasResized; }
    void ClearResizeFlag() { wasResized = false; }

    // Window event queue for deferred processing in Execute(). Public: type visibility only
    // (moved out of private: for the fail-scenario stimulus seam below) — no state exposed.
    struct WindowEvent {
        enum class Type { Resize, Close, Minimize, Maximize, Restore, Focus, Unfocus };
        Type type;
        uint32_t width = 0;   // For Resize events
        uint32_t height = 0;  // For Resize events
    };

#if defined(VIXEN_FAIL_SCENARIOS) && VIXEN_FAIL_SCENARIOS
    // Fail-scenario seam: enqueue a synthetic event exactly where the GLFW callbacks do; the next
    // ExecuteImpl drains it through the production path (width/height update → MessageBus publish).
    void InjectWindowEvent(WindowEvent::Type type, uint32_t w = 0, uint32_t h = 0);
    size_t PendingEventCountForTest() const;
#endif

    // Drain pendingEvents and publish the resulting bus messages (Close/Resize/Minimize/Maximize/
    // Restore/Focus/Unfocus), independent of node Execute(). RenderGraph::RenderFrame() skips node
    // Execute() entirely while renderPaused (see ExecuteImpl's comment) — including this node's own —
    // so a Restore/Maximize event queued by glfwPollEvents() while minimized would otherwise never
    // reach HandleWindowStateChange, and renderPaused could never clear (permanent freeze on
    // minimize). The host calls this once per frame from Update(), which always runs regardless of
    // pause state. ExecuteImpl still calls it too (via the shared drain), so no behavior change on
    // the normal unpaused path; draining an already-empty queue is a no-op either way.
    void ProcessPendingEvents();

    // Asked when the user closes the window; false keeps it open. Unset = every close is granted.
    void SetCloseGuard(std::function<bool()> mayClose) { mayClose_ = std::move(mayClose); }

protected:
	// Template method pattern - override *Impl() methods
	void TypedSetupImpl(TypedSetupContext& ctx) override;
	void TypedCompileImpl(TypedCompileContext& ctx) override;
	void TypedExecuteImpl(TypedExecuteContext& ctx) override;
	void TypedDeviceReleaseImpl(TypedCleanupContext& ctx) override;
	void TypedShutdownImpl(TypedCleanupContext& ctx) override;

private:
    // GLFW event callbacks (replace the Win32 WndProc). They queue WindowEvents for Execute().
    static void OnFramebufferSize(GLFWwindow* w, int width, int height);
    static void OnWindowClose(GLFWwindow* w);
    static void OnWindowFocus(GLFWwindow* w, int focused);
    static void OnWindowIconify(GLFWwindow* w, int iconified);
    static WindowNode* FromGlfw(GLFWwindow* w);

    // Window event queue for deferred processing in Execute(). WindowEvent itself is declared
    // public: above (fail-scenario stimulus seam needs the type visible; no state exposed here).
    // Wait-free overwrite ring (GLFW callbacks publish, ExecuteImpl / ProcessPendingEvents drain): no
    // lock, so a drain that publishes bus messages can never deadlock a callback or itself. 256 events
    // per frame far exceeds any window-event rate; beyond that the oldest are overwritten.
    Vixen::OverwriteRing<WindowEvent, 256> pendingEvents;

    // Shared tail of ExecuteImpl / ProcessPendingEvents: publish everything except Resize (which each
    // caller handles itself, since only ExecuteImpl has a ctx to republish graph-slot outputs through).
    void PublishNonResizeEvent(const WindowEvent& event);

    std::function<bool()> mayClose_;

    uint32_t width = 0;
    uint32_t height = 0;

    // Resize debounce (trailing edge): a live drag fires roughly one WindowResizedMessage per app
    // tick, and each one used to trigger a full SwapChainNode recreation + transitive recompile of
    // ~10 nodes -- 16 recompile waves were observed for a single "slow" drag gesture, starving the
    // render loop enough that the OS compositor showed stale/ghosted frames and input lagged. Instead
    // of acting on every drained Resize event, remember the latest size and only apply it (publish +
    // MarkNeedsRecompile) once kResizeDebounceSeconds has passed with no newer resize -- collapsing a
    // whole drag into a small, bounded number of recompiles while still always settling on the FINAL
    // size (never dropped, just deferred). Checked from both ExecuteImpl and ProcessPendingEvents so
    // the debounce applies whether or not rendering is paused.
    ResizeDebouncer resize_{0.1};

    // Fold one observed framebuffer size into the debouncer (see ResizeDebouncer::Observe).
    void ObserveFramebufferSize(uint32_t w, uint32_t h);
    // Query the window's real framebuffer size and observe it (covers a missed/filtered callback).
    void PollFramebufferSize();
    // True once the debounce interval has elapsed since the pending size last changed.
    bool PendingResizeIsSettled() const;

    GLFWwindow* window = nullptr;
    VkSurfaceKHR surface = VK_NULL_HANDLE;  // Created with the window; both persist across recompiles, destroyed only at final teardown

    VkInstance vkInstance = VK_NULL_HANDLE;  // Cached from input slot for surface cleanup
    PFN_vkDestroySurfaceKHR fpDestroySurfaceKHR = nullptr;

    // Window state
    bool shouldClose = false;
    bool isResizing = false;
    bool wasResized = false;

    // Phase F: Slot index this window corresponds to (for multi-window support)
    uint32_t slotIndex = 0;
};

} // namespace Vixen::RenderGraph
