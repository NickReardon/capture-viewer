// C entry points for the Dear ImGui SDL3 and SDL_GPU backends, which are C++ only.
// cimgui covers the core ImGui API but not the SDL_GPU backend, so this bridge wraps both backends.
#pragma once

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_video.h>

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

bool ui_backend_init(SDL_Window* window, SDL_GPUDevice* device, SDL_GPUTextureFormat color_target_format);
void ui_backend_shutdown(void);
void ui_backend_new_frame(void);
bool ui_backend_process_event(const SDL_Event* event);
// Both use the draw data of the last ImGui::Render call.
void ui_backend_prepare_draw_data(SDL_GPUCommandBuffer* command_buffer);
void ui_backend_render_draw_data(SDL_GPUCommandBuffer* command_buffer, SDL_GPURenderPass* render_pass);

#ifdef __cplusplus
}
#endif
