// Linux: HLSL to DXBC through vkd3d-utils, kept apart from DXVK native's headers (vkd3d declares
// D3DCompile and its blobs with the Windows x64 calling convention, see vkd3d_windows.h).
#pragma once
#include <string>
#include <vector>

#include "common/bytes.h"

namespace rt::gpu {

// D3DCompile; false on failure. `errors` gets the compiler's messages, NUL-terminated.
bool vkd3d_compile(const std::string& src, const char* entry, const char* target, unsigned flags, std::vector<u8>* code,
                   std::vector<u8>* errors);

}  // namespace rt::gpu
