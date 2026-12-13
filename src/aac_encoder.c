/*
 * aac_encoder.c - Media Foundation AAC encoding
 */

#include "aac_encoder.h"
#include "constants.h"
#include "mem_utils.h"
#include "logger.h"
#include <mfapi.h>
#include <mftransform.h>
#include <mferror.h>

/*
 * AAC encoder CLSID: {93AF0C51-2275-45d2-A35B-F2BA21CAED00}
 * Thread Access: [ReadOnly - constant initialized at compile time]
 */
static const GUID CLSID_AACEncoder = {
    0x93AF0C51, 0x2275, 0x45d2, {0xA3, 0x5B, 0xF2, 0xBA, 0x21, 0xCA, 0xED, 0x00}
};

struct AACEncoder {
    IMFTransform* transform;
    IMFMediaType* inputType;
    IMFMediaType* outputType;
    
    AACEncoderCallback callback;
    void* userData;
    
    // Input buffer accumulator
    BYTE* inputBuffer;
    int inputBufferSize;
    int inputBufferUsed;
    
    // Samples per AAC frame (1024 for AAC-LC)
    int samplesPerFrame;
    int bytesPerFrame;
    
    // Timing
    LONGLONG nextTimestamp;
    LONGLONG frameDuration;  // Duration of one AAC frame in 100ns

    // Diagnostic counters (monotonic, never reset)
    LONGLONG pcmBytesIngested;     // Total PCM bytes fed via AACEncoder_Feed
    LONGLONG aacFramesEmitted;     // Total AAC output frames produced
    
    // Encoder config (AudioSpecificConfig)
    BYTE* configData;
    UINT32 configSize;  // UINT32 to match Media Foundation API
    
    BOOL initialized;
};

// Helper: Create PCM input type
static IMFMediaType* CreatePCMType(void) {
    IMFMediaType* type = NULL;
    HRESULT hr = MFCreateMediaType(&type);
    if (FAILED(hr)) return NULL;

    hr = type->lpVtbl->SetGUID(type, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    if (FAILED(hr)) goto fail;
    hr = type->lpVtbl->SetGUID(type, &MF_MT_SUBTYPE, &MFAudioFormat_PCM);
    if (FAILED(hr)) goto fail;
    hr = type->lpVtbl->SetUINT32(type, &MF_MT_AUDIO_SAMPLES_PER_SECOND, AAC_SAMPLE_RATE);
    if (FAILED(hr)) goto fail;
    hr = type->lpVtbl->SetUINT32(type, &MF_MT_AUDIO_NUM_CHANNELS, AAC_CHANNELS);
    if (FAILED(hr)) goto fail;
    hr = type->lpVtbl->SetUINT32(type, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (FAILED(hr)) goto fail;
    hr = type->lpVtbl->SetUINT32(type, &MF_MT_AUDIO_BLOCK_ALIGNMENT, AAC_CHANNELS * 2);
    if (FAILED(hr)) goto fail;
    hr = type->lpVtbl->SetUINT32(type, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, AAC_SAMPLE_RATE * AAC_CHANNELS * 2);
    if (FAILED(hr)) goto fail;

    return type;
fail:
    SAFE_RELEASE(type);
    return NULL;
}

// Helper: Create AAC output type
static IMFMediaType* CreateAACType(void) {
    IMFMediaType* type = NULL;
    HRESULT hr = MFCreateMediaType(&type);
    if (FAILED(hr)) return NULL;

    hr = type->lpVtbl->SetGUID(type, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    if (FAILED(hr)) goto fail;
    hr = type->lpVtbl->SetGUID(type, &MF_MT_SUBTYPE, &MFAudioFormat_AAC);
    if (FAILED(hr)) goto fail;
    hr = type->lpVtbl->SetUINT32(type, &MF_MT_AUDIO_SAMPLES_PER_SECOND, AAC_SAMPLE_RATE);
    if (FAILED(hr)) goto fail;
    hr = type->lpVtbl->SetUINT32(type, &MF_MT_AUDIO_NUM_CHANNELS, AAC_CHANNELS);
    if (FAILED(hr)) goto fail;
    hr = type->lpVtbl->SetUINT32(type, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (FAILED(hr)) goto fail;
    hr = type->lpVtbl->SetUINT32(type, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, AAC_BITRATE / 8);
    if (FAILED(hr)) goto fail;
    hr = type->lpVtbl->SetUINT32(type, &MF_MT_AAC_PAYLOAD_TYPE, 0);  // Raw AAC
    if (FAILED(hr)) goto fail;
    hr = type->lpVtbl->SetUINT32(type, &MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, AAC_LC_PROFILE_LEVEL);
    if (FAILED(hr)) goto fail;

    return type;
fail:
    SAFE_RELEASE(type);
    return NULL;
}

// Process output from encoder
static void ProcessOutput(AACEncoder* encoder) {
    if (!encoder || !encoder->transform) return;
    
    MFT_OUTPUT_DATA_BUFFER outputBuffer = {0};
    DWORD status = 0;
    
    while (1) {
        // Check if we need to provide output sample
        MFT_OUTPUT_STREAM_INFO streamInfo = {0};
        encoder->transform->lpVtbl->GetOutputStreamInfo(encoder->transform, 0, &streamInfo);
        
        IMFSample* outputSample = NULL;
        IMFMediaBuffer* outputMediaBuffer = NULL;
        
        if (!(streamInfo.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
            // We need to provide the sample
            HRESULT hrSample = MFCreateSample(&outputSample);
            if (FAILED(hrSample)) break;
            
            HRESULT hrBuffer = MFCreateMemoryBuffer(streamInfo.cbSize > 0 ? streamInfo.cbSize : AAC_OUTPUT_BUFFER_SIZE, &outputMediaBuffer);
            if (FAILED(hrBuffer)) {
                outputSample->lpVtbl->Release(outputSample);
                break;
            }
            outputSample->lpVtbl->AddBuffer(outputSample, outputMediaBuffer);
            outputBuffer.pSample = outputSample;
        }
        
        outputBuffer.dwStreamID = 0;
        outputBuffer.dwStatus = 0;
        outputBuffer.pEvents = NULL;
        
        HRESULT hr = encoder->transform->lpVtbl->ProcessOutput(
            encoder->transform, 0, 1, &outputBuffer, &status
        );
        
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (outputSample) outputSample->lpVtbl->Release(outputSample);
            if (outputMediaBuffer) outputMediaBuffer->lpVtbl->Release(outputMediaBuffer);
            break;
        }
        
        if (SUCCEEDED(hr) && outputBuffer.pSample) {
            // Get encoded data
            IMFMediaBuffer* buffer = NULL;
            outputBuffer.pSample->lpVtbl->ConvertToContiguousBuffer(outputBuffer.pSample, &buffer);
            
            if (buffer) {
                BYTE* data = NULL;
                DWORD dataLen = 0;
                HRESULT lockHr = buffer->lpVtbl->Lock(buffer, &data, NULL, &dataLen);
                
                if (SUCCEEDED(lockHr)) {
                    LWSR_ASSERT(data != NULL);
                    if (data && dataLen > 0 && encoder->callback) {
                        AACSample sample = {0};
                        sample.data = data;
                        sample.size = dataLen;
                        sample.timestamp = encoder->nextTimestamp;
                        sample.duration = encoder->frameDuration;

                        encoder->callback(&sample, encoder->userData);

                        encoder->nextTimestamp += encoder->frameDuration;
                        encoder->aacFramesEmitted++;
                    }
                    buffer->lpVtbl->Unlock(buffer);
                }
                buffer->lpVtbl->Release(buffer);
            }
        }
        
        if (outputBuffer.pEvents) {
            outputBuffer.pEvents->lpVtbl->Release(outputBuffer.pEvents);
        }
        if (outputSample) outputSample->lpVtbl->Release(outputSample);
        if (outputMediaBuffer) outputMediaBuffer->lpVtbl->Release(outputMediaBuffer);
        
        if (FAILED(hr)) break;
    }
}

// Quick check if AAC encoder is available (for UI validation)
BOOL AACEncoder_IsAvailable(void) {
    IMFTransform* transform = NULL;
    
    // Try direct CLSID first
    HRESULT hr = CoCreateInstance(
        &CLSID_AACEncoder,
        NULL,
        CLSCTX_INPROC_SERVER,
        &IID_IMFTransform,
        (void**)&transform
    );
    
    if (SUCCEEDED(hr) && transform) {
        transform->lpVtbl->Release(transform);
        return TRUE;
    }
    
    // Try MFTEnumEx fallback
    MFT_REGISTER_TYPE_INFO inputInfo = {MFMediaType_Audio, MFAudioFormat_PCM};
    MFT_REGISTER_TYPE_INFO outputInfo = {MFMediaType_Audio, MFAudioFormat_AAC};
    IMFActivate** activates = NULL;
    UINT32 count = 0;
    
    hr = MFTEnumEx(
        MFT_CATEGORY_AUDIO_ENCODER,
        MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
        &inputInfo,
        &outputInfo,
        &activates,
        &count
    );
    
    BOOL available = FALSE;
    if (SUCCEEDED(hr) && activates && count > 0) {
        available = TRUE;
        for (UINT32 i = 0; i < count; i++) {
            activates[i]->lpVtbl->Release(activates[i]);
        }
        CoTaskMemFree(activates);
    }
    
    return available;
}

AACEncoder* AACEncoder_CreateEx(AACEncoderError* outError) {
    AACEncoderError err = AAC_OK;
    AACEncoder* encoder = (AACEncoder*)calloc(1, sizeof(AACEncoder));
    if (!encoder) {
        if (outError) *outError = AAC_ERR_MEMORY;
        return NULL;
    }
    
    // AAC-LC: AAC_SAMPLES_PER_FRAME samples per frame
    encoder->samplesPerFrame = AAC_SAMPLES_PER_FRAME;
    encoder->bytesPerFrame = encoder->samplesPerFrame * AAC_CHANNELS * 2;  // 16-bit stereo
    
    // Frame duration in 100ns units
    encoder->frameDuration = (LONGLONG)encoder->samplesPerFrame * 10000000 / AAC_SAMPLE_RATE;
    
    // Allocate input buffer (hold multiple frames worth)
    encoder->inputBufferSize = encoder->bytesPerFrame * 4;
    encoder->inputBuffer = (BYTE*)malloc(encoder->inputBufferSize);
    if (!encoder->inputBuffer) {
        err = AAC_ERR_MEMORY;
        goto cleanup_fail;
    }
    
    // Create AAC encoder MFT
    HRESULT hr = CoCreateInstance(
        &CLSID_AACEncoder,
        NULL,
        CLSCTX_INPROC_SERVER,
        &IID_IMFTransform,
        (void**)&encoder->transform
    );
    
    if (FAILED(hr)) {
        // Try alternate method - enumerate encoders
        MFT_REGISTER_TYPE_INFO inputInfo = {MFMediaType_Audio, MFAudioFormat_PCM};
        MFT_REGISTER_TYPE_INFO outputInfo = {MFMediaType_Audio, MFAudioFormat_AAC};
        
        IMFActivate** activates = NULL;
        UINT32 count = 0;
        
        hr = MFTEnumEx(
            MFT_CATEGORY_AUDIO_ENCODER,
            MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
            &inputInfo,
            &outputInfo,
            &activates,
            &count
        );
        
        if (SUCCEEDED(hr) && activates) {
            if (count > 0) {
                hr = activates[0]->lpVtbl->ActivateObject(
                    activates[0],
                    &IID_IMFTransform,
                    (void**)&encoder->transform
                );
            }
            
            // Release all activates (even if ActivateObject failed)
            for (UINT32 i = 0; i < count; i++) {
                activates[i]->lpVtbl->Release(activates[i]);
            }
            CoTaskMemFree(activates);
        }
    }
    
    if (!encoder->transform) {
        err = AAC_ERR_ENCODER_NOT_FOUND;
        goto cleanup_fail;
    }
    
    // Set output type first (AAC encoders often need this)
    encoder->outputType = CreateAACType();
    if (encoder->outputType == NULL) {
        err = AAC_ERR_MEMORY;
        goto cleanup_fail;
    }
    hr = encoder->transform->lpVtbl->SetOutputType(encoder->transform, 0, encoder->outputType, 0);
    if (FAILED(hr)) {
        // Try getting available output type
        SAFE_RELEASE(encoder->outputType);
        
        hr = encoder->transform->lpVtbl->GetOutputAvailableType(encoder->transform, 0, 0, &encoder->outputType);
        if (SUCCEEDED(hr)) {
            // Modify to our preferred settings
            encoder->outputType->lpVtbl->SetUINT32(encoder->outputType, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, AAC_BITRATE / 8);
            hr = encoder->transform->lpVtbl->SetOutputType(encoder->transform, 0, encoder->outputType, 0);
        }
    }
    
    // Set input type
    encoder->inputType = CreatePCMType();
    if (encoder->inputType == NULL) {
        err = AAC_ERR_MEMORY;
        goto cleanup_fail;
    }
    hr = encoder->transform->lpVtbl->SetInputType(encoder->transform, 0, encoder->inputType, 0);
    if (FAILED(hr)) {
        SAFE_RELEASE(encoder->inputType);
        
        // Try getting available input type
        hr = encoder->transform->lpVtbl->GetInputAvailableType(encoder->transform, 0, 0, &encoder->inputType);
        if (SUCCEEDED(hr)) {
            hr = encoder->transform->lpVtbl->SetInputType(encoder->transform, 0, encoder->inputType, 0);
        }
    }
    
    if (FAILED(hr)) {
        err = AAC_ERR_TYPE_NEGOTIATION;
        goto cleanup_fail;
    }

    // Type negotiation fallback may have left outputType NULL on failure paths.
    if (encoder->outputType == NULL) {
        err = AAC_ERR_TYPE_NEGOTIATION;
        hr = E_FAIL;
        goto cleanup_fail;
    }

    // Get AudioSpecificConfig from output type
    UINT32 blobSize = 0;
    hr = encoder->outputType->lpVtbl->GetBlobSize(encoder->outputType, &MF_MT_USER_DATA, &blobSize);
    if (SUCCEEDED(hr) && blobSize > 0) {
        encoder->configData = (BYTE*)malloc(blobSize);
        if (encoder->configData) {
            hr = encoder->outputType->lpVtbl->GetBlob(encoder->outputType, &MF_MT_USER_DATA, 
                encoder->configData, blobSize, &encoder->configSize);
            if (FAILED(hr)) {
                // GetBlob failed - free the malloc'd buffer
                free(encoder->configData);
                encoder->configData = NULL;
                encoder->configSize = 0;
            }
        }
    }
    
    // Fallback: generate AudioSpecificConfig if not provided by encoder
    if (!encoder->configData || encoder->configSize == 0) {
        // AAC-LC AudioSpecificConfig: 2 bytes for 48kHz stereo
        // Format: 5 bits audioObjectType (2=AAC-LC) + 4 bits samplingFrequencyIndex (3=48kHz) + 4 bits channelConfiguration (2=stereo) + 3 bits padding
        // = 0x11 0x90 for 48kHz stereo AAC-LC
        encoder->configData = (BYTE*)malloc(2);
        if (encoder->configData) {
            encoder->configData[0] = 0x11;  // AAC-LC (2) << 3 | upper 1 bit of freq index (3)
            encoder->configData[1] = 0x90;  // lower 3 bits of freq index | channels (2) << 3
            encoder->configSize = 2;
        }
    }
    
    // Start streaming
    hr = encoder->transform->lpVtbl->ProcessMessage(encoder->transform, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (FAILED(hr)) {
        Logger_Log("AACEncoder: BEGIN_STREAMING failed 0x%08X\n", hr);
        err = AAC_ERR_START_STREAM;
        goto cleanup_fail;
    }
    
    hr = encoder->transform->lpVtbl->ProcessMessage(encoder->transform, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (FAILED(hr)) {
        Logger_Log("AACEncoder: START_OF_STREAM failed 0x%08X\n", hr);
        err = AAC_ERR_START_STREAM;
        goto cleanup_fail;
    }
    
    encoder->initialized = TRUE;
    if (outError) *outError = AAC_OK;
    return encoder;
    
cleanup_fail:
    if (outError) *outError = (err != AAC_OK) ? err : AAC_ERR_UNKNOWN;
    AACEncoder_Destroy(encoder);
    return NULL;
}

/* Destroy AAC encoder using SAFE_* macros for consistent cleanup */
void AACEncoder_Destroy(AACEncoder* encoder) {
    if (!encoder) return;
    
    /* Send end-of-stream before releasing transform */
    if (encoder->transform) {
        encoder->transform->lpVtbl->ProcessMessage(encoder->transform, MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        encoder->transform->lpVtbl->ProcessMessage(encoder->transform, MFT_MESSAGE_COMMAND_DRAIN, 0);
    }
    
    /* Release in reverse order of acquisition */
    SAFE_RELEASE(encoder->transform);
    SAFE_RELEASE(encoder->inputType);
    SAFE_RELEASE(encoder->outputType);
    SAFE_FREE(encoder->inputBuffer);
    SAFE_FREE(encoder->configData);
    
    free(encoder);
}

void AACEncoder_SetCallback(AACEncoder* encoder, AACEncoderCallback callback, void* userData) {
    // Precondition
    LWSR_ASSERT(encoder != NULL);
    
    if (!encoder) return;
    encoder->callback = callback;
    encoder->userData = userData;
}

BOOL AACEncoder_Feed(AACEncoder* encoder, const BYTE* pcmData, int pcmSize, LONGLONG timestamp) {
    // Preconditions (pcmData can be NULL to trigger buffer processing)
    LWSR_ASSERT(encoder != NULL);
    LWSR_ASSERT(pcmSize >= 0);
    
    if (!encoder || !encoder->transform || !pcmData || pcmSize <= 0) return FALSE;
    
    // Set initial timestamp if not set
    if (encoder->nextTimestamp == 0 && timestamp > 0) {
        encoder->nextTimestamp = timestamp;
    } else if (encoder->nextTimestamp != 0) {
        // Frames held inside the transform make small positive gaps normal.
        LONGLONG expected = encoder->nextTimestamp +
            (LONGLONG)encoder->inputBufferUsed * encoder->frameDuration / encoder->bytesPerFrame;
        LONGLONG gap = timestamp - expected;
        if (gap > 8 * encoder->frameDuration) {
            encoder->nextTimestamp += gap / encoder->frameDuration * encoder->frameDuration;
            Logger_Log("AACEncoder: PCM gap of %lld ms, PTS advanced\n", gap / 10000);
        }
    }
    
    // Add to input buffer
    int offset = 0;
    while (offset < pcmSize) {
        int toCopy = pcmSize - offset;
        int spaceAvailable = encoder->inputBufferSize - encoder->inputBufferUsed;
        if (toCopy > spaceAvailable) toCopy = spaceAvailable;
        if (toCopy == 0) return FALSE;
        
        memcpy(encoder->inputBuffer + encoder->inputBufferUsed, pcmData + offset, toCopy);
        encoder->inputBufferUsed += toCopy;
        encoder->pcmBytesIngested += toCopy;
        offset += toCopy;
        
        // Process complete frames
        while (encoder->inputBufferUsed >= encoder->bytesPerFrame) {
            // Create input sample
            IMFSample* sample = NULL;
            IMFMediaBuffer* buffer = NULL;
            
            HRESULT hr = MFCreateSample(&sample);
            if (FAILED(hr)) break;
            
            hr = MFCreateMemoryBuffer(encoder->bytesPerFrame, &buffer);
            if (FAILED(hr)) {
                sample->lpVtbl->Release(sample);
                break;
            }
            
            BYTE* bufData = NULL;
            hr = buffer->lpVtbl->Lock(buffer, &bufData, NULL, NULL);
            if (FAILED(hr)) {
                buffer->lpVtbl->Release(buffer);
                sample->lpVtbl->Release(sample);
                break;
            }
            LWSR_ASSERT(bufData != NULL);
            if (!bufData) {
                buffer->lpVtbl->Unlock(buffer);
                buffer->lpVtbl->Release(buffer);
                sample->lpVtbl->Release(sample);
                break;
            }
            memcpy(bufData, encoder->inputBuffer, encoder->bytesPerFrame);
            buffer->lpVtbl->Unlock(buffer);
            buffer->lpVtbl->SetCurrentLength(buffer, encoder->bytesPerFrame);
            
            sample->lpVtbl->AddBuffer(sample, buffer);
            sample->lpVtbl->SetSampleTime(sample, encoder->nextTimestamp);
            sample->lpVtbl->SetSampleDuration(sample, encoder->frameDuration);
            
            // Feed to encoder
            hr = encoder->transform->lpVtbl->ProcessInput(encoder->transform, 0, sample, 0);
            
            buffer->lpVtbl->Release(buffer);
            sample->lpVtbl->Release(sample);
            
            // Shift input buffer
            encoder->inputBufferUsed -= encoder->bytesPerFrame;
            if (encoder->inputBufferUsed > 0) {
                memmove(encoder->inputBuffer, encoder->inputBuffer + encoder->bytesPerFrame, encoder->inputBufferUsed);
            }
            
            if (SUCCEEDED(hr)) {
                ProcessOutput(encoder);
            }
        }
    }
    
    return TRUE;
}

BOOL AACEncoder_GetConfig(AACEncoder* encoder, BYTE** configData, int* configSize) {
    // Preconditions
    LWSR_ASSERT(encoder != NULL);
    LWSR_ASSERT(configData != NULL);
    LWSR_ASSERT(configSize != NULL);
    
    if (!encoder || !configData || !configSize) return FALSE;
    
    if (encoder->configData && encoder->configSize > 0) {
        *configData = encoder->configData;
        *configSize = (int)encoder->configSize;  // Safe cast - config is small
        return TRUE;
    }
    
    return FALSE;
}

LONGLONG AACEncoder_GetPcmBytesIngested(AACEncoder* encoder) {
    if (!encoder) return 0;
    return encoder->pcmBytesIngested;
}

LONGLONG AACEncoder_GetLastEmittedTimestamp(AACEncoder* encoder) {
    if (!encoder) return 0;
    /* nextTimestamp points at the PTS the NEXT emitted frame will receive,
     * so the most recent emitted frame's PTS is (nextTimestamp - frameDuration).
     * Returns 0 if no frames have been emitted yet. */
    if (encoder->aacFramesEmitted <= 0) return 0;
    return encoder->nextTimestamp - encoder->frameDuration;
}

LONGLONG AACEncoder_GetFramesEmitted(AACEncoder* encoder) {
    if (!encoder) return 0;
    return encoder->aacFramesEmitted;
}
