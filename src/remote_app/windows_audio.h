// ActivateAudioInterfaceAsync invokes this handler on a COM worker. It never
// owns a window or a connection, so closing the window can cancel a pending open.
class Activation final : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
    std::atomic<ULONG> refs{1};

  public:
    std::atomic<bool> done{false};
    ComPtr<IAudioClient> client;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
        if (!out) return E_POINTER;
        if (iid == IID_IUnknown || iid == __uuidof(IActivateAudioInterfaceCompletionHandler))
            *out = static_cast<IActivateAudioInterfaceCompletionHandler *>(this);
        else if (iid == __uuidof(IAgileObject))
            *out = static_cast<IAgileObject *>(this);
        else {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = --refs;
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation *op) override {
        HRESULT status = E_FAIL;
        ComPtr<IUnknown> result;
        if (SUCCEEDED(op->GetActivateResult(&status, &result)) && SUCCEEDED(status) && result)
            result.As(&client);
        done.store(true);
        return S_OK;
    }
};

struct ProcessAudio {
    ComPtr<Activation> pending;
    ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    std::deque<float> pcm;

    explicit ProcessAudio(DWORD pid) {
        static HMODULE library = LoadLibraryExW(L"Mmdevapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!library) return;
        auto activate = reinterpret_cast<decltype(&ActivateAudioInterfaceAsync)>(
            GetProcAddress(library, "ActivateAudioInterfaceAsync"));
        if (!activate) return;
        // AUDIOCLIENT_ACTIVATION_PARAMS layout, also for SDKs predating build 20348.
        struct {
            DWORD type, process, mode;
        } params{1, pid, 0}; // INCLUDE_TARGET_PROCESS_TREE
        PROPVARIANT value{};
        value.vt = VT_BLOB;
        value.blob = {sizeof(params), reinterpret_cast<BYTE *>(&params)};
        pending.Attach(new Activation);
        if (FAILED(activate(L"VAD\\Process_Loopback", __uuidof(IAudioClient), &value, pending.Get(),
                            &operation)))
            pending.Reset();
    }
    ~ProcessAudio() {
        if (client) client->Stop();
    }
    bool start() {
        if (!pending || !pending->done.load()) return false;
        client = pending->client;
        pending.Reset();
        operation.Reset();
        WAVEFORMATEX wave{WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
        if (!client ||
            FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                      AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
                                      1000000, 0, &wave, nullptr)) ||
            FAILED(client->GetService(IID_PPV_ARGS(capture.GetAddressOf()))))
            return false;
        if (FAILED(client->Start())) {
            capture.Reset();
            return false;
        }
        return true;
    }
    bool read(float *out, size_t count) {
        if (!capture && !start()) return false;
        UINT32 frames = 0;
        for (int i = 0; i < 8 && SUCCEEDED(capture->GetNextPacketSize(&frames)) && frames; i++) {
            BYTE *bytes = nullptr;
            DWORD flags = 0;
            if (FAILED(capture->GetBuffer(&bytes, &frames, &flags, nullptr, nullptr))) return false;
            if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) pcm.clear();
            auto samples = reinterpret_cast<const int16_t *>(bytes);
            for (size_t j = 0; j < frames * 2; j++)
                pcm.push_back(!samples || (flags & AUDCLNT_BUFFERFLAGS_SILENT) ? 0.f : samples[j] / 32768.f);
            if (FAILED(capture->ReleaseBuffer(frames))) return false;
        }
        while (pcm.size() > count * 6)
            pcm.pop_front();
        if (pcm.size() < count) return false;
        for (size_t i = 0; i < count; i++) {
            out[i] = pcm.front();
            pcm.pop_front();
        }
        return true;
    }
};
