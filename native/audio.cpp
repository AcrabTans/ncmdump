#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <wmcodecdsp.h>
#include <wrl/client.h>
#include <algorithm>

using Microsoft::WRL::ComPtr;

namespace {
struct MediaSession {
    HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT media = SUCCEEDED(com) ? MFStartup(MF_VERSION) : com;
    ~MediaSession() {
        if (SUCCEEDED(media)) MFShutdown();
        if (SUCCEEDED(com)) CoUninitialize();
    }
};

#define CHECK(call) do { if (const HRESULT hr = (call); FAILED(hr)) return hr; } while (false)

HRESULT select_mp3_type(IMFTransform* encoder, UINT32 rate, UINT32 channels, UINT32 kbps) {
    for (DWORD index = 0;; ++index) {
        ComPtr<IMFMediaType> candidate;
        const HRESULT result = encoder->GetOutputAvailableType(0, index, &candidate);
        if (result == MF_E_NO_MORE_TYPES) return MF_E_INVALIDMEDIATYPE;
        if (FAILED(result)) return result;
        if (MFGetAttributeUINT32(candidate.Get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 0) == rate &&
            MFGetAttributeUINT32(candidate.Get(), MF_MT_AUDIO_NUM_CHANNELS, 0) == channels &&
            MFGetAttributeUINT32(candidate.Get(), MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 0) == kbps * 125) {
            return encoder->SetOutputType(0, candidate.Get(), 0);
        }
    }
}

HRESULT drain_encoder(IMFTransform* encoder, IMFByteStream* destination, bool& wrote_audio) {
    MFT_OUTPUT_STREAM_INFO info{};
    CHECK(encoder->GetOutputStreamInfo(0, &info));
    for (;;) {
        ComPtr<IMFSample> provided;
        if (!(info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
            ComPtr<IMFMediaBuffer> buffer;
            const DWORD size = (std::max)(info.cbSize, 65536UL);
            CHECK(MFCreateAlignedMemoryBuffer(size, info.cbAlignment ? info.cbAlignment - 1 : MF_1_BYTE_ALIGNMENT, &buffer));
            CHECK(MFCreateSample(&provided));
            CHECK(provided->AddBuffer(buffer.Get()));
        }
        MFT_OUTPUT_DATA_BUFFER output{};
        output.pSample = provided.Get();
        DWORD flags = 0;
        const HRESULT result = encoder->ProcessOutput(0, 1, &output, &flags);
        if (output.pEvents) output.pEvents->Release();
        ComPtr<IMFSample> supplied;
        if (output.pSample != provided.Get()) supplied.Attach(output.pSample);
        if (result == MF_E_TRANSFORM_NEED_MORE_INPUT) return S_OK;
        if (FAILED(result)) return result;
        if (!output.pSample) return MF_E_INVALID_STREAM_DATA;
        ComPtr<IMFMediaBuffer> buffer;
        CHECK(output.pSample->ConvertToContiguousBuffer(&buffer));
        BYTE* data = nullptr;
        DWORD size = 0;
        CHECK(buffer->Lock(&data, nullptr, &size));
        ULONG written = 0;
        const HRESULT write = size ? destination->Write(data, size, &written) : S_OK;
        buffer->Unlock();
        if (FAILED(write)) return write;
        if (size != written) return E_FAIL;
        wrote_audio = wrote_audio || size != 0;
    }
}
}

extern "C" long encode_flac_as_mp3(const wchar_t* input, const wchar_t* output, unsigned int kbps, unsigned int* stage) noexcept {
    const MediaSession session;
    *stage = 1;
    CHECK(session.media);

    constexpr DWORD audio = static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM);
    ComPtr<IMFSourceReader> reader;
    *stage = 2;
    CHECK(MFCreateSourceReaderFromURL(input, nullptr, &reader));
    CHECK(reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE));
    CHECK(reader->SetStreamSelection(audio, TRUE));
    ComPtr<IMFMediaType> source;
    CHECK(reader->GetNativeMediaType(audio, 0, &source));
    UINT32 input_rate = 0, input_channels = 0;
    CHECK(source->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &input_rate));
    CHECK(source->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &input_channels));

    UINT32 rate = input_rate == 32000 || input_rate == 44100 || input_rate == 48000
        ? input_rate : (input_rate % 11025 == 0 ? 44100 : 48000);
    const UINT32 channels = input_channels == 1 ? 1 : 2;
    *stage = 4;
    ComPtr<IMFTransform> encoder;
    CHECK(CoCreateInstance(CLSID_MP3ACMCodecWrapper, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&encoder)));
    *stage = 7;
    HRESULT selected = select_mp3_type(encoder.Get(), rate, channels, kbps);
    if (selected == MF_E_INVALIDMEDIATYPE && rate != 48000) {
        rate = 48000;
        selected = select_mp3_type(encoder.Get(), rate, channels, kbps);
    }
    // Some Windows encoders expose the higher rates only in two-channel mode.
    UINT32 output_channels = channels;
    if (selected == MF_E_INVALIDMEDIATYPE && channels == 1) {
        output_channels = 2;
        selected = select_mp3_type(encoder.Get(), rate, output_channels, kbps);
    }
    CHECK(selected);
    *stage = 8;
    ComPtr<IMFMediaType> pcm;
    CHECK(encoder->GetInputAvailableType(0, 0, &pcm));
    CHECK(encoder->SetInputType(0, pcm.Get(), 0));
    *stage = 3;
    CHECK(reader->SetCurrentMediaType(audio, nullptr, pcm.Get()));
    ComPtr<IMFMediaType> actual;
    CHECK(reader->GetCurrentMediaType(audio, &actual));
    UINT32 actual_rate = 0, actual_channels = 0, actual_bits = 0;
    CHECK(actual->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &actual_rate));
    CHECK(actual->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &actual_channels));
    CHECK(actual->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &actual_bits));
    if (actual_rate != rate || actual_channels != output_channels || actual_bits != 16)
        return MF_E_INVALIDMEDIATYPE;

    *stage = 10;
    ComPtr<IMFByteStream> bytes;
    CHECK(MFCreateFile(MF_ACCESSMODE_WRITE, MF_OPENMODE_FAIL_IF_EXIST, MF_FILEFLAGS_NONE, output, &bytes));
    *stage = 9;
    CHECK(encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
    CHECK(encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));

    *stage = 5;
    bool wrote_audio = false;
    for (;;) {
        DWORD flags = 0;
        ComPtr<IMFSample> sample;
        CHECK(reader->ReadSample(audio, 0, nullptr, &flags, nullptr, &sample));
        if (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED))
            return MF_E_INVALIDMEDIATYPE;
        if (sample) {
            CHECK(encoder->ProcessInput(0, sample.Get(), 0));
            CHECK(drain_encoder(encoder.Get(), bytes.Get(), wrote_audio));
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    }
    *stage = 6;
    CHECK(encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0));
    CHECK(encoder->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0));
    CHECK(drain_encoder(encoder.Get(), bytes.Get(), wrote_audio));
    if (!wrote_audio) return MF_E_INVALID_STREAM_DATA;
    return bytes->Flush();
}
