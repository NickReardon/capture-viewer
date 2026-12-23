// Files built into the executable. CMakeLists.txt writes embedded_files.c from them.
#pragma once

extern const char embedded_quirks[]; // data/quirks.json

typedef struct EmbeddedLicense
{
    const char* name;
    const char* text;
} EmbeddedLicense;

// Capture Viewer's own license, data/THIRD_PARTY_NOTICES.txt, then the license of every library.
extern const EmbeddedLicense embedded_licenses[];
extern const int embedded_license_count;
