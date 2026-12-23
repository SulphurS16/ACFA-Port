#include "runtime/linux/vkd3d_compile.h"

#include <vkd3d_utils.h>

namespace rt::gpu {
namespace {

void take(ID3DBlob* blob, std::vector<u8>* out) {
  const u8* p = static_cast<const u8*>(blob->GetBufferPointer());
  out->assign(p, p + blob->GetBufferSize());
  blob->Release();
}

}  // namespace

bool vkd3d_compile(const std::string& src, const char* entry, const char* target, unsigned flags, std::vector<u8>* code,
                   std::vector<u8>* errors) {
  ID3DBlob* blob = nullptr;
  ID3DBlob* err = nullptr;
  HRESULT hr = D3DCompile(src.data(), src.size(), nullptr, nullptr, nullptr, entry, target, flags, 0, &blob, &err);
  if (err) {
    take(err, errors);
    errors->push_back(0);
  }
  if (blob) take(blob, code);
  return SUCCEEDED(hr);
}

}  // namespace rt::gpu
