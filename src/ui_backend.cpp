#include "ui_backend.h"

#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlgpu3.h"

extern "C" bool ui_backend_init(SDL_Window* window, SDL_GPUDevice* device, SDL_GPUTextureFormat color_target_format)
{
    if (!ImGui_ImplSDL3_InitForSDLGPU(window))
    {
        return false;
    }
    ImGui_ImplSDLGPU3_InitInfo init_info;
    init_info.Device = device;
    init_info.ColorTargetFormat = color_target_format;
    init_info.MSAASamples = SDL_GPU_SAMPLECOUNT_1;
    if (!ImGui_ImplSDLGPU3_Init(&init_info))
    {
        ImGui_ImplSDL3_Shutdown();
        return false;
    }
    return true;
}

extern "C" void ui_backend_shutdown(void)
{
    ImGui_ImplSDLGPU3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
}

extern "C" void ui_backend_new_frame(void)
{
    ImGui_ImplSDLGPU3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
}

extern "C" bool ui_backend_process_event(const SDL_Event* event)
{
    return ImGui_ImplSDL3_ProcessEvent(event);
}

extern "C" void ui_backend_prepare_draw_data(SDL_GPUCommandBuffer* command_buffer)
{
    ImGui_ImplSDLGPU3_PrepareDrawData(ImGui::GetDrawData(), command_buffer);
}

extern "C" void ui_backend_render_draw_data(SDL_GPUCommandBuffer* command_buffer, SDL_GPURenderPass* render_pass)
{
    ImGui_ImplSDLGPU3_RenderDrawData(ImGui::GetDrawData(), command_buffer, render_pass);
}
