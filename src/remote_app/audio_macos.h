#include <deque>
#import "process_audio_macos.h"

#import <libproc.h>

// ScreenCaptureKit can mix sibling processes launched by a common shell,
// even when they have different bundle identifiers. Limit capture to an
// independently launched GUI app and fail closed for ambiguous owners.
API_AVAILABLE(macos(14.0))
static bool independentAudioSource(SCRunningApplication *app) {
    pid_t pid = app.processID;
    proc_bsdshortinfo info{};
    return pid > 0 && app.bundleIdentifier.length &&
           proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 0, &info, sizeof(info)) == sizeof(info) &&
           info.pbsi_ppid == 1 && info.pbsi_pgid == info.pbsi_pid;
}

API_AVAILABLE(macos(14.0))
@interface RDAppAudio : NSObject <SCStreamOutput> {
    std::deque<float> samples;
    std::shared_ptr<RDProcessTap> tap API_AVAILABLE(macos(14.2));
    NSTimeInterval checkAt;
    pid_t pid;
}
@property (weak) SCStream *stream;
@property(atomic) BOOL received;
- (bool)attach:(SCStream *)stream pid:(pid_t)process;
- (void)stop;
- (bool)read:(float *)out count:(size_t)count;
@end

@implementation RDAppAudio
- (bool)attach:(SCStream *)stream pid:(pid_t)process {
    pid = process;
    checkAt = NSProcessInfo.processInfo.systemUptime + 1.5;
    self.stream = stream;
    dispatch_queue_t queue = dispatch_queue_create("com.carriez.rustdesk.app.audio", DISPATCH_QUEUE_SERIAL);
    if (![stream addStreamOutput:self type:SCStreamOutputTypeAudio sampleHandlerQueue:queue error:nil]) {
        self.stream = nil;
        return false;
    }
    return true;
}
- (void)stopTap {
    if (@available(macOS 14.2, *)) {
        if (!tap) return;
        auto old = std::move(tap);
        old->cancelled = true;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            (void)old;
        });
    }
}
- (void)stop {
    [self stopTap];
    SCStream *stream = self.stream;
    self.stream = nil;
    [stream removeStreamOutput:self type:SCStreamOutputTypeAudio error:nil];
}
- (void)stream:(SCStream *)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sample
                   ofType:(SCStreamOutputType)type {
    if (type != SCStreamOutputTypeAudio || !CMSampleBufferDataIsReady(sample) || stream != self.stream)
        return;
    auto format = CMSampleBufferGetFormatDescription(sample);
    auto asbd = format ? CMAudioFormatDescriptionGetStreamBasicDescription(format) : nullptr;
    if (!asbd || asbd->mFormatID != kAudioFormatLinearPCM ||
        !(asbd->mFormatFlags & kAudioFormatFlagIsFloat) || asbd->mBitsPerChannel != 32 ||
        asbd->mChannelsPerFrame != 2 || asbd->mSampleRate != 48000)
        return;
    CMItemCount n = CMSampleBufferGetNumSamples(sample);
    if (n <= 0 || n > 4800) return;
    bool planar = asbd->mFormatFlags & kAudioFormatFlagIsNonInterleaved;
    struct {
        AudioBufferList list;
        AudioBuffer second;
    } buffers{};
    // Core Media can reject a two-buffer list for an interleaved sample.
    size_t listSize = planar ? sizeof(buffers) : sizeof(AudioBufferList);
    CMBlockBufferRef block = nullptr;
    if (CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(sample, nullptr, &buffers.list, listSize,
                                                                nullptr, nullptr, 0, &block) != noErr)
        return;
    auto audio = buffers.list.mBuffers;
    size_t size = n * sizeof(float) * (planar ? 1 : 2);
    if (buffers.list.mNumberBuffers == (planar ? 2 : 1) && audio[0].mData && audio[0].mDataByteSize >= size &&
        (!planar || (audio[1].mData && audio[1].mDataByteSize >= size))) {
        auto left = static_cast<const float *>(audio[0].mData);
        auto right = planar ? static_cast<const float *>(audio[1].mData) : left + 1;
        self.received = YES;
        @synchronized(self) {
            for (int i = 0; i < n; i++) {
                samples.push_back(left[planar ? i : i * 2]);
                samples.push_back(right[planar ? i : i * 2]);
            }
            while (samples.size() > 6 * 960)
                samples.pop_front();
        }
    }
    if (block) CFRelease(block);
}
- (bool)read:(float *)out count:(size_t)count {
    if (@available(macOS 14.2, *)) {
        if (self.received) {
            [self stopTap];
        } else if (tap) {
            return tap->read(out, count);
        } else if (self.stream && NSProcessInfo.processInfo.systemUptime >= checkAt) {
            checkAt = NSProcessInfo.processInfo.systemUptime + 1;
            if (AudioObjectID process = RDProcessTap::playing(pid)) {
                auto pending = std::make_shared<RDProcessTap>();
                tap = pending;
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                    pending->start(process);
                });
            }
        }
    }
    @synchronized(self) {
        if (samples.size() < count) return false;
        for (size_t i = 0; i < count; ++i) {
            out[i] = samples.front();
            samples.pop_front();
        }
        return true;
    }
}
@end
