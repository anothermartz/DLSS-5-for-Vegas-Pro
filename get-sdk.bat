@echo off
rem Downloads the few public headers the plugin needs, at fixed versions, from their official repositories.
setlocal
cd /d "%~dp0"
set DLSS=https://raw.githubusercontent.com/NVIDIA/DLSS/9981c6350dc58c0ce21f024fd65e31e851c31689/include
set NVOF=https://raw.githubusercontent.com/NVIDIA/NVIDIAOpticalFlowSDK/edb50da3cf849840d680249aa6dbef248ebce2ca
set OFX=https://raw.githubusercontent.com/AcademySoftwareFoundation/openfx/3f379671c6be49870b02a08fa33eee2ab63dd1cb/include
for %%d in (dlss nvof openfx) do if not exist sdk\%%d mkdir sdk\%%d
for %%f in (nvsdk_ngx.h nvsdk_ngx_defs.h nvsdk_ngx_params.h) do curl -fsSL "%DLSS%/%%f" -o "sdk\dlss\%%f" || goto fail
curl -fsSL "%NVOF%/nvOpticalFlowCommon.h" -o sdk\nvof\nvOpticalFlowCommon.h || goto fail
for %%f in (ofxCore.h ofxImageEffect.h ofxMultiThread.h ofxParam.h ofxProperty.h ofxPixels.h ofxMessage.h ofxMemory.h ofxInteract.h ofxDrawSuite.h) do curl -fsSL "%OFX%/%%f" -o "sdk\openfx\%%f" || goto fail
echo SDK HEADERS OK
exit /b 0
:fail
echo Download failed.
exit /b 1
