/*
 * gpu_converter.c - D3D11 Video Processor BGRA→NV12 Conversion
 * 
 * SHARED BY: replay_buffer.c, recording.c
 * 
 * Zero-copy GPU color space conversion using D3D11 Video Processor.
 * Converts captured BGRA textures to NV12 format required by NVENC.
 *
 * ERROR HANDLING PATTERN:
 * - Goto-cleanup (fail label) for Init with multiple resource allocations
 * - HRESULT checks use FAILED()/SUCCEEDED() macros exclusively
 * - All D3D11 errors are logged with HRESULT values
 * - Returns BOOL/NULL to propagate errors; callers must check
 */

#include "gpu_converter.h"
#include "logger.h"
#include "constants.h"
#include "mem_utils.h"
#include <dxgi.h>

#define GPULog Logger_Log

BOOL GPUConverter_Init(GPUConverter* conv, ID3D11Device* device, int width, int height) {
    // Preconditions
    LWSR_ASSERT(conv != NULL);
    LWSR_ASSERT(device != NULL);
    LWSR_ASSERT(width > 0);
    LWSR_ASSERT(height > 0);
    
    if (!conv || !device) return FALSE;
    
    ZeroMemory(conv, sizeof(GPUConverter));
    conv->width = width;
    conv->height = height;
    
    HRESULT hr;
    
    // Get device context
    device->lpVtbl->GetImmediateContext(device, &conv->context);
    if (!conv->context) {
        GPULog("GPUConverter: Failed to get device context\n");
        goto fail;  // Use goto for consistent cleanup pattern
    }
    
    // Get video device interface
    hr = device->lpVtbl->QueryInterface(device, &IID_ID3D11VideoDevice, (void**)&conv->videoDevice);
    if (FAILED(hr)) {
        GPULog("GPUConverter: QueryInterface ID3D11VideoDevice failed: 0x%08X\n", hr);
        goto fail;
    }
    
    // Get video context interface
    hr = conv->context->lpVtbl->QueryInterface(conv->context, &IID_ID3D11VideoContext, (void**)&conv->videoContext);
    if (FAILED(hr)) {
        GPULog("GPUConverter: QueryInterface ID3D11VideoContext failed: 0x%08X\n", hr);
        goto fail;
    }
    
    // Create video processor enumerator
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc = {0};
    contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    contentDesc.InputWidth = width;
    contentDesc.InputHeight = height;
    contentDesc.OutputWidth = width;
    contentDesc.OutputHeight = height;
    contentDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    
    hr = conv->videoDevice->lpVtbl->CreateVideoProcessorEnumerator(
        conv->videoDevice, &contentDesc, &conv->processorEnum);
    if (FAILED(hr)) {
        GPULog("GPUConverter: CreateVideoProcessorEnumerator failed: 0x%08X\n", hr);
        goto fail;
    }
    
    // Create video processor
    hr = conv->videoDevice->lpVtbl->CreateVideoProcessor(
        conv->videoDevice, conv->processorEnum, 0, &conv->videoProcessor);
    if (FAILED(hr)) {
        GPULog("GPUConverter: CreateVideoProcessor failed: 0x%08X\n", hr);
        goto fail;
    }
    
    // Explicit so the output matches the BT.709 limited range VUI tags NVENC writes
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCs = {0};
    inCs.Usage = 0;          // playback
    inCs.RGB_Range = 0;      // full range RGB 0-255
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs = {0};
    outCs.Usage = 0;         // playback
    outCs.YCbCr_Matrix = 1;  // BT.709
    outCs.YCbCr_xvYCC = 0;   // conventional YCbCr
    outCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    conv->videoContext->lpVtbl->VideoProcessorSetStreamColorSpace(
        conv->videoContext, conv->videoProcessor, 0, &inCs);
    conv->videoContext->lpVtbl->VideoProcessorSetOutputColorSpace(
        conv->videoContext, conv->videoProcessor, &outCs);
    
    // Create NV12 output texture
    D3D11_TEXTURE2D_DESC texDesc = {0};
    texDesc.Width = width;
    texDesc.Height = height;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_NV12;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_DEFAULT;
    texDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
    texDesc.CPUAccessFlags = 0;
    texDesc.MiscFlags = 0;
    
    hr = device->lpVtbl->CreateTexture2D(device, &texDesc, NULL, &conv->outputTexture);
    if (FAILED(hr)) {
        GPULog("GPUConverter: CreateTexture2D (NV12) failed: 0x%08X\n", hr);
        goto fail;
    }
    
    // Create output view for video processor
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputViewDesc = {0};
    outputViewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    outputViewDesc.Texture2D.MipSlice = 0;
    
    hr = conv->videoDevice->lpVtbl->CreateVideoProcessorOutputView(
        conv->videoDevice, (ID3D11Resource*)conv->outputTexture,
        conv->processorEnum, &outputViewDesc, &conv->outputView);
    if (FAILED(hr)) {
        GPULog("GPUConverter: CreateVideoProcessorOutputView failed: 0x%08X\n", hr);
        goto fail;
    }
    
    conv->initialized = TRUE;
    GPULog("GPUConverter: Initialized %dx%d BGRA→NV12 (D3D11 Video Processor)\n", width, height);
    return TRUE;
    
fail:
    GPUConverter_Shutdown(conv);
    return FALSE;
}

ID3D11Texture2D* GPUConverter_Convert(GPUConverter* conv, ID3D11Texture2D* bgraTexture) {
    // Preconditions
    LWSR_ASSERT(conv != NULL);
    LWSR_ASSERT(bgraTexture != NULL);
    
    if (!conv->initialized || !bgraTexture) return NULL;
    
    HRESULT hr;
    
    // Create input view for this texture (recreate each time for different textures)
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputViewDesc = {0};
    inputViewDesc.FourCC = 0;  // Use texture format
    inputViewDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    inputViewDesc.Texture2D.MipSlice = 0;
    inputViewDesc.Texture2D.ArraySlice = 0;
    
    ID3D11VideoProcessorInputView* inputView = NULL;
    hr = conv->videoDevice->lpVtbl->CreateVideoProcessorInputView(
        conv->videoDevice, (ID3D11Resource*)bgraTexture,
        conv->processorEnum, &inputViewDesc, &inputView);
    
    if (FAILED(hr)) {
        GPULog("GPUConverter: CreateVideoProcessorInputView failed: 0x%08X\n", hr);
        return NULL;
    }
    
    // Configure video processor stream
    D3D11_VIDEO_PROCESSOR_STREAM stream = {0};
    stream.Enable = TRUE;
    stream.OutputIndex = 0;
    stream.InputFrameOrField = 0;
    stream.PastFrames = 0;
    stream.FutureFrames = 0;
    stream.ppPastSurfaces = NULL;
    stream.pInputSurface = inputView;
    stream.ppFutureSurfaces = NULL;
    stream.ppPastSurfacesRight = NULL;
    stream.pInputSurfaceRight = NULL;
    stream.ppFutureSurfacesRight = NULL;
    
    // Run the video processor (BGRA → NV12 conversion on GPU)
    hr = conv->videoContext->lpVtbl->VideoProcessorBlt(
        conv->videoContext, conv->videoProcessor,
        conv->outputView, 0, 1, &stream);
    
    inputView->lpVtbl->Release(inputView);
    
    if (FAILED(hr)) {
        GPULog("GPUConverter: VideoProcessorBlt failed: 0x%08X\n", hr);
        return NULL;
    }
    
    return conv->outputTexture;
}

/* Shutdown GPU converter using SAFE_RELEASE for consistent cleanup */
void GPUConverter_Shutdown(GPUConverter* conv) {
    if (!conv) return;
    
    /* Release in reverse order of acquisition */
    SAFE_RELEASE(conv->outputView);
    SAFE_RELEASE(conv->outputTexture);
    SAFE_RELEASE(conv->videoProcessor);
    SAFE_RELEASE(conv->processorEnum);
    SAFE_RELEASE(conv->videoContext);
    SAFE_RELEASE(conv->videoDevice);
    SAFE_RELEASE(conv->context);
    
    conv->initialized = FALSE;
}
