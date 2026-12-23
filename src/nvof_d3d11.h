// Direct3D 11 entry points of NVIDIA Optical Flow; common types come from NVIDIA's BSD header.
#pragma once
#include <d3d11_4.h>
#include "nvOpticalFlowCommon.h"
struct NvofD3D11Api {
  NV_OF_STATUS(NVOFAPI* create)(ID3D11Device*, ID3D11DeviceContext*, NvOFHandle*);
  PFNNVOFINIT init;
  NV_OF_STATUS(NVOFAPI* formatCount)(NvOFHandle, NV_OF_BUFFER_USAGE, NV_OF_MODE, uint32_t*);
  NV_OF_STATUS(NVOFAPI* formats)(NvOFHandle, NV_OF_BUFFER_USAGE, NV_OF_MODE, DXGI_FORMAT*);
  NV_OF_STATUS(NVOFAPI* registerResource)(NvOFHandle, ID3D11Resource*, NvOFGPUBufferHandle*);
  NV_OF_STATUS(NVOFAPI* unregisterResource)(NvOFGPUBufferHandle);
  PFNNVOFEXECUTE execute;
  PFNNVOFDESTROY destroy;
  PFNNVOFGETLASTERROR lastError;
  PFNNVOFGETCAPS caps;
};
