/**
 * @file EditorMainFramebufferService.cpp
 * @brief Editor main-framebuffer helper implementation
 */

#include "Editor/EditorMainFramebufferService.h"
#include "Render/Context/RenderContext.h"
#include "RHI/RHIDevice.h"

#include <glad/glad.h>
#include <GLFW/glfw3.h>

namespace RVX::Editor
{

bool EditorMainFramebufferService::CanUseOpenGLDefaultFramebuffer(
    RenderContext* renderContext) const
{
    return renderContext &&
           renderContext->IsInitialized() &&
           renderContext->GetDevice() &&
           renderContext->GetDevice()->GetBackendType() == RHIBackendType::OpenGL;
}

EditorMainFramebufferClearResult
EditorMainFramebufferService::ClearDefaultFramebuffer(
    const EditorMainFramebufferClearDesc& desc) const
{
    EditorMainFramebufferClearResult result;
    result.attempted = true;
    result.openGLDefaultFramebufferAvailable =
        CanUseOpenGLDefaultFramebuffer(desc.renderContext);
    if (!result.openGLDefaultFramebufferAvailable)
    {
        result.fallbackReason =
            "OpenGL main framebuffer is unavailable until the Editor owns an RHI swap chain";
        return result;
    }
    if (!desc.window)
    {
        result.fallbackReason = "Main framebuffer window unavailable";
        return result;
    }

    int displayW = 0;
    int displayH = 0;
    glfwGetFramebufferSize(desc.window, &displayW, &displayH);
    if (displayW <= 0 || displayH <= 0)
    {
        result.fallbackReason = "Main framebuffer has invalid dimensions";
        return result;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, displayW, displayH);
    glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    result.cleared = true;
    result.width = static_cast<uint32>(displayW);
    result.height = static_cast<uint32>(displayH);
    return result;
}

EditorMainFramebufferPresentResult EditorMainFramebufferService::Present(
    const EditorMainFramebufferPresentDesc& desc) const
{
    EditorMainFramebufferPresentResult result;
    result.attempted = true;
    if (desc.useMainSwapChain ||
        (desc.renderContext && desc.renderContext->HasAcquiredPresentationImage()))
    {
        if (!desc.renderContext)
        {
            result.fallbackReason = "RenderContext unavailable";
            return result;
        }

        const RHIPresentResult presentResult = desc.renderContext->Present();
        result.presented = IsRHIPresentAccepted(presentResult);
        result.mainSwapChainPresented = result.presented;
        if (!result.presented)
        {
            result.fallbackReason = presentResult == RHIPresentResult::Failed
                ? "Main swap-chain presentation failed"
                : "Main swap chain did not accept presentation";
        }
        return result;
    }

    if (!desc.window)
    {
        result.fallbackReason = "Main framebuffer window unavailable";
        return result;
    }

    if (glfwGetWindowAttrib(desc.window, GLFW_CLIENT_API) == GLFW_NO_API)
    {
        result.fallbackReason = "Main window has no OpenGL context for fallback presentation";
        return result;
    }

    static_cast<void>(glfwGetError(nullptr));
    glfwSwapBuffers(desc.window);
    result.glfwSwapBuffersUsed = true;
    result.presented = glfwGetError(nullptr) == GLFW_NO_ERROR;
    if (!result.presented)
    {
        result.fallbackReason = "GLFW buffer swap failed";
    }
    return result;
}

} // namespace RVX::Editor
