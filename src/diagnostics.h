// Exit diagnostics: leaves a last log line for every way the process can end, and a minidump on a
// Windows crash. Kept apart from main.c because <windows.h> clashes with the WinMain typedefs that
// SDL_main.h adds to that file.
#pragma once

void diagnostics_install_exit_handlers(void);
// Call on the normal shutdown path, after which the exit hook stays quiet.
void diagnostics_mark_clean_exit(void);
// Unbuffered write to stderr and the log file that is safe in a signal handler.
void diagnostics_write_raw(const char* message);
