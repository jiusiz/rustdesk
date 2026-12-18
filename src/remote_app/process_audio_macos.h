#import <CoreAudio/CATapDescription.h>
#import <CoreAudio/AudioHardwareTapping.h>
#include <atomic>
#include <memory>

// Use only the selected process if ScreenCaptureKit is silent while this PID
// is playing. A tap has its own TCC check, which can block until the user replies.
struct API_AVAILABLE(macos(14.2)) RDProcessTap {
    AudioObjectID tap = 0, device = 0;
    AudioDeviceIOProcID io = nullptr;
    std::atomic<bool> cancelled{false};
    static constexpr unsigned capacity = 960 * 6;
    float pcm[capacity]{};
    std::atomic<unsigned> written{0}, consumed{0};
    double phase = 0;

    static AudioObjectID playing(pid_t pid) {
        AudioObjectPropertyAddress addr{kAudioHardwarePropertyTranslatePIDToProcessObject,
                                        kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        AudioObjectID process = 0;
        UInt32 bytes = sizeof(process), running = 0;
        if (pid <= 0 ||
            AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, sizeof(pid), &pid, &bytes,
                                       &process) != noErr ||
            !process)
            return 0;
        addr.mSelector = kAudioProcessPropertyIsRunningOutput;
        return AudioObjectGetPropertyData(process, &addr, 0, nullptr, &bytes, &running) == noErr && running
                   ? process
                   : 0;
    }

    void start(AudioObjectID process) {
        auto desc = [[CATapDescription alloc] initStereoMixdownOfProcesses:@[ @(process) ]];
        desc.privateTap = YES;
        if (cancelled || AudioHardwareCreateProcessTap(desc, &tap) != noErr) return;
        AudioObjectPropertyAddress addr{kAudioTapPropertyFormat, kAudioObjectPropertyScopeGlobal,
                                        kAudioObjectPropertyElementMain};
        AudioStreamBasicDescription format{};
        UInt32 size = sizeof(format);
        if (AudioObjectGetPropertyData(tap, &addr, 0, nullptr, &size, &format) != noErr ||
            format.mFormatID != kAudioFormatLinearPCM || format.mBitsPerChannel != 32 ||
            !(format.mFormatFlags & kAudioFormatFlagIsFloat) || format.mChannelsPerFrame != 2 ||
            format.mSampleRate < 8000 || format.mSampleRate > 192000)
            return;
        NSDictionary *spec = @{
            @kAudioAggregateDeviceNameKey : @"RustDesk RemoteApp",
            @kAudioAggregateDeviceUIDKey : NSUUID.UUID.UUIDString,
            @kAudioAggregateDeviceIsPrivateKey : @YES,
            @kAudioAggregateDeviceTapAutoStartKey : @YES,
            @kAudioAggregateDeviceTapListKey : @[
                @{@kAudioSubTapUIDKey : desc.UUID.UUIDString,
                  @kAudioSubTapDriftCompensationKey : @YES}
            ]
        };
        if (AudioHardwareCreateAggregateDevice((__bridge CFDictionaryRef)spec, &device) != noErr) return;
        // Never allocate, lock or call the network on the Core Audio IO thread.
        if (AudioDeviceCreateIOProcIDWithBlock(&io, device, nullptr,
                                               ^(const AudioTimeStamp *, const AudioBufferList *input,
                                                 const AudioTimeStamp *, AudioBufferList *,
                                                 const AudioTimeStamp *) {
                                                   if (!cancelled && input) push(input, format.mSampleRate);
                                               }) != noErr ||
            cancelled)
            return;
        if (AudioDeviceStart(device, io) != noErr) cancelled = true;
    }

    void push(const AudioBufferList *input, double rate) {
        if (!input->mNumberBuffers || input->mNumberBuffers > 2) return;
        auto b = input->mBuffers;
        unsigned step = input->mNumberBuffers == 2 ? 1 : 2;
        if (!b[0].mData || b[0].mNumberChannels != step ||
            (step == 1 &&
             (!b[1].mData || b[1].mNumberChannels != 1 || b[1].mDataByteSize != b[0].mDataByteSize)))
            return;
        auto left = static_cast<const float *>(b[0].mData);
        auto right = step == 1 ? static_cast<const float *>(b[1].mData) : left + 1;
        unsigned frames = b[0].mDataByteSize / sizeof(float) / step;
        unsigned pos = written.load(), end = consumed.load() + capacity;
        for (; phase < frames; phase += rate / 48000.) {
            if (pos == end) {
                phase = 0;
                break;
            }
            unsigned i = unsigned(phase), next = i + 1 < frames ? i + 1 : i;
            float k = phase - i;
            pcm[pos++ % capacity] = left[i * step] * (1 - k) + left[next * step] * k;
            pcm[pos++ % capacity] = right[i * step] * (1 - k) + right[next * step] * k;
        }
        if (phase >= frames) phase -= frames;
        written.store(pos);
    }

    bool read(float *out, size_t count) {
        unsigned pos = consumed.load();
        if (written.load() - pos < count) return false;
        for (size_t i = 0; i < count; ++i)
            out[i] = pcm[pos++ % capacity];
        consumed.store(pos);
        return true;
    }

    ~RDProcessTap() {
        if (io) {
            AudioDeviceStop(device, io);
            AudioDeviceDestroyIOProcID(device, io);
        }
        if (device) AudioHardwareDestroyAggregateDevice(device);
        if (tap) AudioHardwareDestroyProcessTap(tap);
    }
};
