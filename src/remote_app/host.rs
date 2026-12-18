use super::{message, packet, pixels, Union, MAX_POPUPS, MAX_WINDOWS};
use crate::server::{
    audio_service::{AudioEncoder, AUDIO_DATA_SIZE_U8},
    video_qos::VideoQoS,
    video_service::ram_encoder_config,
    Sender,
};
use base::message_proto::{
    AppCatalog, AppGeometry, AppWindow, InstalledApp, LoginRequest, OptionMessage, RemoteApp,
    SupportedDecoding,
};
#[cfg(any(windows, test))]
use hbb_common::tokio::sync::OnceCell;
use hbb_common::{anyhow::anyhow, log, tokio::time::Instant, ResultType};
#[cfg(feature = "hwcodec")]
use scrap::codec::{EncoderApi, EncoderCfg};
use scrap::{codec::Encoder, CodecFormat, EncodeInput, PixelBuffer, Pixfmt};
use std::{
    collections::HashMap,
    ffi::{c_char, c_void, CStr},
    sync::{
        atomic::{AtomicBool, Ordering},
        mpsc::{self, SyncSender},
        Arc,
    },
    time::Duration,
};

#[cfg(any(windows, test))]
mod session;
#[cfg(windows)]
mod worker;
#[cfg(windows)]
pub(crate) use worker::worker_main;

type Handle = *mut c_void;
type AddWindow = extern "C" fn(Handle, u32, *const c_char);
type AddApp = extern "C" fn(Handle, u64, *const c_char, bool, *const u8, usize);
type Deliver = extern "C" fn(Handle, *const u8, usize, u32, u32, i32, i32, u32, u32);
extern "C" {
    #[cfg(target_os = "macos")]
    fn ra_available() -> bool;
    #[cfg(windows)]
    fn ra_probe_capture(result: *mut CaptureProbe) -> bool;
    fn ra_create() -> Handle;
    fn ra_destroy(context: Handle);
    fn ra_list(context: Handle, add: AddWindow, out: Handle) -> i32;
    fn ra_scan(context: Handle, grid: bool);
    fn ra_window_info(
        context: Handle,
        id: u32,
        emit: extern "C" fn(Handle, u64, *const c_char, *const u8, usize),
        out: Handle,
    );
    fn ra_apps(context: Handle, add: AddApp, out: Handle) -> bool;
    #[cfg(target_os = "macos")]
    fn ra_launch(context: Handle, token: u64) -> bool;
    #[cfg(windows)]
    #[link_name = "ra_launch"]
    fn launch_from_catalog(
        context: Handle,
        token: u64,
        start: extern "C" fn(*const u16, usize) -> bool,
    ) -> bool;
    fn ra_match(context: Handle, add: AddWindow, out: Handle) -> i32;
    fn ra_cancel(context: Handle);
    fn ra_open(context: Handle, stream: u32, window: u32) -> bool;
    fn ra_close(context: Handle, stream: u32);
    fn ra_refresh(context: Handle);
    fn ra_popups(context: Handle, stream: u32, ids: *mut u32, capacity: i32) -> i32;
    fn ra_take(context: Handle, stream: u32, surface: u32, deliver: Deliver, out: Handle) -> i32;
    fn ra_audio_source(context: Handle, stream: u32) -> u32;
    fn ra_audio(context: Handle, stream: u32, data: *mut f32, count: usize) -> bool;
    fn ra_retry(context: Handle, stream: u32);
    fn ra_geometry(
        context: Handle,
        stream: u32,
        emit: extern "C" fn(Handle, u32, u32, *const c_char),
        out: Handle,
    );
    fn ra_resize(context: Handle, stream: u32, w: u32, h: u32) -> bool;
    fn ra_text(context: Handle, stream: u32, text: *const u16, n: usize) -> bool;
    fn ra_input(
        context: Handle,
        stream: u32,
        surface: u32,
        kind: i32,
        x: u32,
        y: u32,
        code: i32,
        mods: u32,
    ) -> bool;
}

#[cfg(windows)]
unsafe fn ra_launch(context: Handle, token: u64) -> bool {
    extern "C" fn start(path: *const u16, len: usize) -> bool {
        use crate::platform::windows::{is_elevated, is_root, run_exe_direct};

        // Never launch a Start menu entry with a privileged token.
        if path.is_null()
            || !(1..=255).contains(&len)
            || is_root()
            || !matches!(is_elevated(None), Ok(false))
        {
            return false;
        }
        let Ok(path) = String::from_utf16(unsafe { std::slice::from_raw_parts(path, len) }) else {
            return false;
        };
        !path.contains(['"', '\0']) && run_exe_direct(&path, Vec::new(), true).is_ok()
    }
    launch_from_catalog(context, token, start)
}

#[cfg(target_os = "macos")]
pub fn available() -> bool {
    unsafe { ra_available() }
}

#[cfg(any(windows, test))]
#[repr(C)]
#[derive(Default, serde_derive::Serialize, serde_derive::Deserialize)]
struct CaptureProbe {
    tid: u32,
    init: i32,
    session_name: i32,
    session_factory: i32,
    check: i32,
    supported: i32,
    item_name: i32,
    item_factory: i32,
}

#[cfg(any(windows, test))]
#[derive(serde_derive::Serialize, serde_derive::Deserialize)]
struct ProbeReport {
    session: Option<u32>,
    local_system: bool,
    probe: CaptureProbe,
    available: bool,
}

#[cfg(windows)]
fn probe_windows_capture() -> ProbeReport {
    let local_system = crate::platform::is_root();
    let mut probe = CaptureProbe::default();
    let available = !local_system && unsafe { ra_probe_capture(&mut probe) };
    ProbeReport {
        session: crate::platform::get_current_process_session_id(),
        local_system,
        probe,
        available,
    }
}

#[cfg(windows)]
fn report_probe(pid: u32, report: ProbeReport) -> bool {
    let ProbeReport {
        session,
        local_system,
        probe,
        available,
    } = report;
    let details = format!(
        "RemoteApp WGC probe pid={pid} tid={} session={session:?} local_system={local_system} \
         init=0x{:08X} session_name=0x{:08X} session_factory=0x{:08X} \
         check=0x{:08X} supported={} item_name=0x{:08X} item_factory=0x{:08X} available={available}",
        probe.tid,
        probe.init,
        probe.session_name,
        probe.session_factory,
        probe.check,
        probe.supported,
        probe.item_name,
        probe.item_factory,
    );
    if available {
        hbb_common::throttled_log!(Duration::from_secs(5), info, "{details}");
    } else {
        hbb_common::throttled_log!(Duration::from_secs(5), warn, "{details}");
    }
    available
}

#[cfg(any(windows, test))]
async fn capture_available<F>(supported: &OnceCell<()>, probe: impl FnOnce() -> F) -> bool
where
    F: std::future::Future<Output = ResultType<bool>>,
{
    // A failed WinRT probe must leave the next connection free to try again.
    supported
        .get_or_try_init(|| async {
            match probe().await {
                Ok(true) => Ok(()),
                Ok(false) => Err(()),
                Err(err) => {
                    hbb_common::throttled_log!(
                        Duration::from_secs(5),
                        warn,
                        "RemoteApp WGC probe worker failed: {err:#}"
                    );
                    Err(())
                }
            }
        })
        .await
        .is_ok()
}

#[cfg(windows)]
pub async fn windows_available() -> bool {
    static SUPPORTED: OnceCell<()> = OnceCell::const_new();
    let probe = capture_available(&SUPPORTED, || async {
        if crate::platform::is_root() {
            worker::probe().await
        } else {
            let report = hbb_common::tokio::task::spawn_blocking(probe_windows_capture).await?;
            Ok(report_probe(std::process::id(), report))
        }
    });
    // Bound the entire wait including other connections' unsuccessful probes.
    match hbb_common::tokio::time::timeout(worker::START_TIMEOUT, probe).await {
        Ok(available) => available,
        Err(_) => {
            hbb_common::throttled_log!(
                Duration::from_secs(5),
                warn,
                "RemoteApp WGC probe timed out"
            );
            false
        }
    }
}

struct Capture(Handle);

impl Drop for Capture {
    fn drop(&mut self) {
        unsafe { ra_destroy(self.0) }
    }
}

fn grid_icon(icon: *const u8, len: usize) -> Vec<u8> {
    if icon.is_null() || len != 48 * 48 * 4 {
        return Vec::new();
    }
    let bgra = unsafe { std::slice::from_raw_parts(icon, len) };
    zstd::bulk::compress(bgra, 1).unwrap_or_else(|err| {
        log::trace!("Cannot compress RemoteApp icon: {err}");
        Vec::new()
    })
}

extern "C" fn add_app(
    out: Handle,
    token: u64,
    name: *const c_char,
    running: bool,
    icon: *const u8,
    len: usize,
) {
    if name.is_null() {
        return;
    }
    let catalog = unsafe { &mut *out.cast::<AppCatalog>() };
    let mut app = InstalledApp {
        token,
        name: unsafe { CStr::from_ptr(name) }
            .to_string_lossy()
            .chars()
            .take(256)
            .collect(),
        running,
        ..Default::default()
    };
    if !icon.is_null() && len == 24 * 24 * 4 {
        app.icon_bgra = unsafe { std::slice::from_raw_parts(icon, len) }
            .to_vec()
            .into();
    } else {
        app.grid_icon = grid_icon(icon, len).into();
    }
    catalog.apps.push(app);
}

fn describe_windows(ctx: Handle, catalog: &mut AppCatalog) {
    extern "C" fn describe(
        out: Handle,
        token: u64,
        name: *const c_char,
        icon: *const u8,
        len: usize,
    ) {
        let (window, windows_only) = unsafe { &mut *out.cast::<(&mut AppWindow, bool)>() };
        window.app_token = token;
        if !name.is_null() {
            window.app_name = unsafe { CStr::from_ptr(name) }
                .to_string_lossy()
                .chars()
                .take(256)
                .collect();
        }
        // Full catalogs already contain the app icon. Launch replies only include windows.
        if token == 0 || *windows_only {
            window.grid_icon = grid_icon(icon, len).into();
        }
    }
    for window in &mut catalog.windows {
        let id = window.id;
        let mut out = (window, catalog.apps.is_empty());
        unsafe { ra_window_info(ctx, id, describe, std::ptr::addr_of_mut!(out).cast()) };
    }
}

extern "C" fn geometry(out: Handle, w: u32, h: u32, title: *const c_char) {
    let g = unsafe { &mut *out.cast::<AppGeometry>() };
    g.width_points = w;
    g.height_points = h;
    if !title.is_null() {
        g.title = unsafe { CStr::from_ptr(title) }
            .to_string_lossy()
            .chars()
            .take(256)
            .collect();
    }
}

extern "C" fn add_window(out: Handle, id: u32, title: *const c_char) {
    if title.is_null() {
        return;
    }
    let catalog = unsafe { &mut *out.cast::<AppCatalog>() };
    catalog.windows.push(AppWindow {
        id,
        title: unsafe { CStr::from_ptr(title) }
            .to_string_lossy()
            .chars()
            .take(256)
            .collect(),
        ..Default::default()
    });
}

#[derive(Default)]
struct Frame {
    app: RemoteApp,
    bgra: Vec<u8>,
    quality: f32,
    refresh: Option<Refresh>,
}

extern "C" fn capture(
    out: Handle,
    data: *const u8,
    stride: usize,
    w: u32,
    h: u32,
    left: i32,
    top: i32,
    dx: u32,
    dy: u32,
) {
    // The CVPixelBuffer is locked only for this synchronous callback.
    let frame = unsafe { &mut *out.cast::<Frame>() };
    let (width, height) = if cfg!(target_os = "macos") && frame.app.surface == 0 {
        (w.saturating_add(w % 2), h.saturating_add(h % 2))
    } else {
        (w, h)
    };
    let Some(n) = pixels(width, height) else {
        return;
    };
    let row = w as usize * 4;
    if data.is_null() || stride < row || stride > 65536 {
        return;
    }
    frame.app.width = width;
    frame.app.height = height;
    frame.app.left = left;
    frame.app.top = top;
    frame.app.extent_x = dx;
    frame.app.extent_y = dy;
    frame.bgra.reserve(n * 4);
    for y in 0..h as usize {
        let line = unsafe { std::slice::from_raw_parts(data.add(y * stride), row) };
        frame.bgra.extend_from_slice(line);
        if width != w {
            frame.bgra.extend_from_slice(&line[row - 4..]);
        }
    }
    if height != h {
        let last = frame.bgra.len() - width as usize * 4;
        frame.bgra.extend_from_within(last..);
    }
}

// A rectangular video codec discards alpha. Extend only the connected transparent
// ends of corner rows, leaving the rest of the window and popup alpha untouched.
#[cfg(any(target_os = "macos", test))]
fn fill_window_corners(pixels: &mut [u8], width: usize, height: usize) {
    let dx = (width / 2).min(64);
    let dy = (height / 2).min(64);
    for y in (0..dy).chain(height - dy..height) {
        let row = &mut pixels[y * width * 4..(y + 1) * width * 4];
        for right in [false, true] {
            let at = |i| if right { (width - 1 - i) * 4 } else { i * 4 };
            if row[at(0) + 3] == 255 {
                continue;
            }
            if let Some(edge) = (1..dx).find(|&i| row[at(i) + 3] == 255) {
                let src = at(edge);
                for x in 0..edge {
                    row.copy_within(src..src + 4, at(x));
                }
            }
        }
    }
}

#[derive(Clone, Copy)]
struct VideoSettings {
    format: CodecFormat,
    i444: bool,
}

impl VideoSettings {
    fn for_peer(peer: Option<SupportedDecoding>) -> Self {
        let (format, i444) = peer
            .map(Encoder::negotiate_for_peer)
            .unwrap_or((CodecFormat::VP9, false));
        Self { format, i444 }
    }
}

fn session_qos(options: &OptionMessage) -> VideoQoS {
    // This QoS instance has exactly one subscriber. Never register a monitor.
    let mut qos = VideoQoS::default();
    qos.on_connection_open(0);
    qos.new_display("app".into());
    qos.set_support_changing_quality("app", true);
    let quality = options.image_quality.value();
    if quality > 0 || options.custom_image_quality > 0 {
        qos.user_image_quality(
            0,
            if quality > 0 {
                quality
            } else {
                options.custom_image_quality
            },
        );
    }
    if options.custom_fps > 0 {
        qos.user_custom_fps(0, options.custom_fps as _);
    }
    qos.update_display_data("app", 0);
    qos
}

fn owns_audio_source(id: u32, sources: &[(u32, u32)]) -> bool {
    sources.iter().any(|&(stream, pid)| {
        stream == id && pid != 0 && !sources.iter().any(|&(other, p)| p == pid && other < id)
    })
}

struct Video {
    settings: VideoSettings,
    encoder: Option<Encoder>,
    yuv: Vec<u8>,
    scratch: Vec<u8>,
    previous: Vec<u8>,
    repeats: u8,
    quality: f32,
}

impl Video {
    fn new(settings: VideoSettings) -> Self {
        Self {
            settings,
            encoder: None,
            yuv: Vec::new(),
            scratch: Vec::new(),
            previous: Vec::new(),
            repeats: 0,
            quality: 0.0,
        }
    }

    fn fallback(&mut self) {
        self.settings.format = CodecFormat::VP9;
        self.settings.i444 = false;
        self.encoder = None;
    }

    fn encode(&mut self, frame: &mut Frame, ms: i64) -> ResultType<bool> {
        if let Some(refresh) = &frame.refresh {
            match refresh {
                Refresh::Keyframe => self.encoder = None,
                Refresh::Fallback => self.fallback(),
            }
            frame.app.refresh = true;
        }
        // A static window may never supply another sample. Give a previously
        // working codec a fresh encoder before giving up on the negotiated format.
        let was_running = self.encoder.is_some();
        let mut result = self.try_encode(frame, ms);
        if was_running
            && result
                .as_ref()
                .is_err_and(|e| !e.is::<scrap::VpxNoOutput>())
        {
            self.encoder = None;
            result = self.try_encode(frame, ms);
        }
        if let Err(e) = &result {
            if !e.is::<scrap::VpxNoOutput>()
                && (self.settings.format != CodecFormat::VP9 || self.settings.i444)
            {
                log::trace!("RemoteApp encoder fallback: {e}");
                self.fallback();
                return self.try_encode(frame, ms);
            }
        }
        result
    }

    fn try_encode(&mut self, frame: &mut Frame, ms: i64) -> ResultType<bool> {
        let (w, h) = (frame.app.width as usize, frame.app.height as usize);
        if !self.encoder.as_ref().is_some_and(|enc| {
            let fmt = enc.yuvfmt();
            fmt.w == w && fmt.h == h
        }) {
            let cfg = ram_encoder_config(self.settings.format, w, h, frame.quality, None);
            self.encoder = Some(match cfg {
                // Encoder::new resets the global desktop codec on hardware failure.
                #[cfg(feature = "hwcodec")]
                EncoderCfg::HWRAM(_) => Encoder {
                    codec: Box::new(scrap::hwcodec::HwRamEncoder::new(cfg, false)?),
                },
                _ => Encoder::new(cfg, self.settings.i444)?,
            });
            self.quality = frame.quality;
            self.previous.clear();
        }
        let encoder = self
            .encoder
            .as_mut()
            .ok_or_else(|| anyhow!("Encoder unavailable"))?;
        // Like scrap's Quartz capturer, suppress unchanged pixels. Retain the
        // owned frame instead of copying it or pinning a WindowServer buffer.
        let unchanged = frame.bgra == self.previous;
        if unchanged {
            // video_service also permits delayed encoders to drain a still image.
            if encoder.latency_free() || self.repeats >= 10 {
                return Ok(false);
            }
            self.repeats += 1;
        } else {
            self.repeats = 0;
        }
        if self.quality != frame.quality && encoder.support_changing_quality() {
            encoder.set_quality(frame.quality)?;
            self.quality = frame.quality;
        }
        if !unchanged {
            self.previous.clear();
            let captured = PixelBuffer::new(&frame.bgra, Pixfmt::BGRA, w, h);
            scrap::convert::convert_to_yuv(
                &captured,
                encoder.yuvfmt(),
                &mut self.yuv,
                &mut self.scratch,
            )?;
        }
        // Like video_service, feed a static image again while VideoToolbox warms up.
        let mut timestamp = ms;
        for retry in 0..3 {
            match encoder.encode_to_message(EncodeInput::YUV(&self.yuv), timestamp) {
                Ok(video) => {
                    frame.app.set_video(video);
                    self.previous = std::mem::take(&mut frame.bgra);
                    return Ok(true);
                }
                Err(_) if !encoder.latency_free() && retry < 2 => {
                    std::thread::sleep(Duration::from_millis(16));
                    timestamp += 16;
                }
                Err(err) => return Err(err),
            }
        }
        Err(anyhow!("Encoder has no output"))
    }
}

fn send(tx: &Sender, app: RemoteApp) {
    if tx.send((Instant::now(), Arc::new(message(app)))).is_err() {
        log::trace!("RemoteApp session ended");
    }
}

enum Refresh {
    Keyframe,
    Fallback,
}

struct Window {
    frames: SyncSender<Frame>,
    completed: mpsc::Receiver<u64>,
    queued: HashMap<u32, u64>,
    popups: HashMap<u32, RemoteApp>,
    last: Instant,
    audio: Option<AudioEncoder>,
    audio_pending: bool,
    refresh: Option<Refresh>,
}

impl Window {
    fn new(tx: Sender, settings: VideoSettings) -> std::io::Result<Self> {
        let (frames, rx) = mpsc::sync_channel::<Frame>(1);
        let (done, completed) = mpsc::channel();
        std::thread::Builder::new()
            .name("app-encoder".into())
            .spawn(move || {
                let start = Instant::now();
                let mut video = Video::new(settings);
                while let Ok(mut frame) = rx.recv() {
                    match video.encode(&mut frame, start.elapsed().as_millis() as i64) {
                        Ok(true) => {
                            send(&tx, frame.app);
                            continue;
                        }
                        Ok(false) => {}
                        Err(error) if error.is::<scrap::VpxNoOutput>() => {}
                        Err(error) => {
                            video.encoder = None;
                            hbb_common::throttled_log!(
                                Duration::from_secs(5),
                                warn,
                                "RemoteApp skipped video frame: {error}"
                            );
                        }
                    }
                    // No packet will be dequeued for this serial. Release its slot locally.
                    if done.send(frame.app.serial).is_err() {
                        break;
                    }
                }
            })?;
        Ok(Self {
            frames,
            completed,
            queued: HashMap::new(),
            popups: HashMap::new(),
            last: Instant::now(),
            audio: None,
            audio_pending: false,
            refresh: None,
        })
    }

    fn poll_audio(&mut self, ctx: Handle, id: u32, tx: &Sender, enabled: bool) {
        if !enabled {
            if self.audio.take().is_some() {
                unsafe { ra_audio(ctx, id, std::ptr::null_mut(), 0) };
            }
            return;
        }
        if self.audio_pending {
            return;
        }
        if self.audio.is_none() {
            self.audio = AudioEncoder::application()
                .map_err(|e| log::trace!("Opus unavailable: {e}"))
                .ok();
        }
        let Some(encoder) = self.audio.as_mut() else {
            return;
        };
        let mut samples = [0f32; AUDIO_DATA_SIZE_U8 / 4];
        if unsafe { ra_audio(ctx, id, samples.as_mut_ptr(), samples.len()) } {
            match encoder.application_frame(&samples) {
                Ok(Some(frame)) => {
                    send(tx, packet(id, Union::Audio(frame)));
                    self.audio_pending = true;
                }
                Ok(None) => {}
                Err(e) => log::trace!("RemoteApp audio frame: {e}"),
            }
        }
    }

    fn fetched(&mut self, surface: u32, serial: u64) {
        if self.queued.get(&surface) == Some(&serial) {
            self.queued.remove(&surface);
        }
    }

    fn poll(
        &mut self,
        ctx: Handle,
        id: u32,
        tx: &Sender,
        serial: &mut u64,
        active: bool,
        qos: &mut VideoQoS,
    ) -> bool {
        if let Ok(seq) = self.completed.try_recv() {
            self.fetched(0, seq);
        }
        let mut g = AppGeometry::new();
        unsafe { ra_geometry(ctx, id, geometry, (&mut g as *mut AppGeometry).cast()) };
        if g.width_points > 0 && g.height_points > 0 {
            send(tx, packet(id, Union::Geometry(g)));
        }
        let mut ids = [0; MAX_POPUPS];
        let count = unsafe { ra_popups(ctx, id, ids.as_mut_ptr(), MAX_POPUPS as i32) };
        if count < 0 {
            return false;
        }
        let visible = &ids[..count as usize];
        self.popups.retain(|&old, _| {
            if !visible.contains(&old) {
                self.queued.remove(&old);
                let mut app = packet(id, Union::Removed(true));
                app.surface = old;
                send(tx, app);
                return false;
            }
            true
        });
        // Coalesce samples before encoding, never discard an encoded reference frame.
        for &surface in visible.iter().chain([0].iter()) {
            if self.queued.contains_key(&surface) {
                continue;
            }
            let interval = if active {
                qos.spf().as_millis()
            } else {
                qos.spf().as_millis().max(80)
            };
            if surface == 0 && self.last.elapsed().as_millis() < interval {
                continue;
            }
            let mut frame = Frame::default();
            frame.app.surface = surface;
            match unsafe { ra_take(ctx, id, surface, capture, (&mut frame as *mut Frame).cast()) } {
                0 => continue,
                1 if !frame.bgra.is_empty() => {}
                -1 if surface == 0 => return false,
                _ => continue,
            }
            *serial += 1;
            frame.app.stream = id;
            // RemoteApp has its own transport queue. The desktop login's
            // video_ack_required flag does not govern native application windows.
            frame.app.local_pacing = true;
            if surface == 0 {
                #[cfg(target_os = "macos")]
                fill_window_corners(
                    &mut frame.bgra,
                    frame.app.width as usize,
                    frame.app.height as usize,
                );
                frame.app.serial = *serial;
                self.last = Instant::now();
                qos.update_display_data("app", 1);
                frame.quality = qos.ratio();
                frame.refresh = self.refresh.take();
                match self.frames.try_send(frame) {
                    Ok(()) => {}
                    Err(mpsc::TrySendError::Full(frame)) => {
                        self.refresh = frame.refresh;
                        continue;
                    }
                    Err(mpsc::TrySendError::Disconnected(_)) => return false,
                }
            } else {
                let Ok(bytes) = zstd::bulk::compress(&frame.bgra, 1) else {
                    log::trace!("RemoteApp skipped popup frame");
                    continue;
                };
                frame.app.set_overlay(bytes.into());
                if self.popups.get(&surface) == Some(&frame.app) {
                    continue;
                }
                // The compressed bytes are shared, independent of the delivery serial.
                self.popups.insert(surface, frame.app.clone());
                frame.app.serial = *serial;
                send(tx, frame.app);
            }
            self.queued.insert(surface, *serial);
        }
        true
    }
}

#[cfg_attr(
    any(windows, test),
    derive(serde_derive::Serialize, serde_derive::Deserialize)
)]
enum Feedback {
    Fetched(u32, u32, u64),
    Delay(u32),
    Outstanding(u128),
    AudioPermission(bool),
    AudioFetched(u32),
}

enum Route {
    Local {
        feedback: mpsc::Sender<Feedback>,
        commands: SyncSender<RemoteApp>,
    },
    #[cfg(windows)]
    User(worker::Bridge),
}

pub struct Host {
    route: Route,
    running: Arc<AtomicBool>,
}

impl Drop for Host {
    fn drop(&mut self) {
        self.running.store(false, Ordering::Release);
    }
}

impl Host {
    fn start(tx: &Sender, login: &LoginRequest) -> std::io::Result<Self> {
        #[cfg(windows)]
        if crate::platform::is_root() {
            let running = Arc::new(AtomicBool::new(true));
            let bridge = worker::Bridge::start(tx.clone(), login, running.clone());
            return Ok(Self {
                route: Route::User(bridge),
                running,
            });
        }
        Self::local(tx, session_qos(&login.option))
    }

    fn local(tx: &Sender, qos: VideoQoS) -> std::io::Result<Self> {
        let (commands, rx) = mpsc::sync_channel(128);
        let (feedback, events) = mpsc::channel();
        let running = Arc::new(AtomicBool::new(true));
        let alive = running.clone();
        let sender = tx.clone();
        std::thread::Builder::new()
            .name("app-capture".into())
            .spawn(move || {
                run(rx, sender, &alive, events, qos);
                alive.store(false, Ordering::Release);
            })?;
        Ok(Self {
            route: Route::Local { commands, feedback },
            running,
        })
    }

    async fn command(&self, app: RemoteApp) -> bool {
        // Under pressure a pointer sample can be superseded. Keep button/key
        // transitions in FIFO order, including the release after a drag.
        let motion = app.has_input() && app.input().kind.value() == 2;
        match &self.route {
            Route::Local { commands, .. } => match commands.try_send(app) {
                Ok(()) => true,
                Err(mpsc::TrySendError::Disconnected(_)) => false,
                Err(mpsc::TrySendError::Full(_)) if motion => true,
                Err(mpsc::TrySendError::Full(app)) => {
                    let commands = commands.clone();
                    match hbb_common::tokio::task::spawn_blocking(move || commands.send(app)).await
                    {
                        Ok(result) => result.is_ok(),
                        Err(e) => {
                            log::trace!("RemoteApp input delivery failed: {e}");
                            false
                        }
                    }
                }
            },
            #[cfg(windows)]
            Route::User(bridge) => bridge.command(app, motion).await,
        }
    }

    fn feedback(&self, event: Feedback) {
        match &self.route {
            Route::Local { feedback, .. } => {
                if feedback.send(event).is_err() {
                    log::trace!("RemoteApp capture ended");
                }
            }
            #[cfg(windows)]
            Route::User(bridge) => bridge.feedback(event),
        }
    }

    pub fn audio_permission(&self, enabled: bool) {
        self.feedback(Feedback::AudioPermission(enabled));
    }

    pub fn fetched(&self, app: &RemoteApp) {
        if app.has_audio() {
            self.feedback(Feedback::AudioFetched(app.stream));
        }
        if app.local_pacing && app.serial != 0 {
            self.feedback(Feedback::Fetched(app.stream, app.surface, app.serial));
        }
    }

    pub fn delay(&self, ms: u32) {
        self.feedback(Feedback::Delay(ms));
    }

    pub fn outstanding(&self, elapsed: u128) {
        if elapsed > 2000 {
            self.feedback(Feedback::Outstanding(elapsed));
        }
    }

    pub async fn handle(
        slot: &mut Option<Self>,
        tx: &Sender,
        mut app: RemoteApp,
        login: &LoginRequest,
    ) {
        if !login.remote_app_only() {
            app.include_apps = false;
            app.include_audio = false;
            if app.has_launch() {
                return;
            }
        }
        if !matches!(
            app.union.as_ref(),
            Some(
                Union::List(true)
                    | Union::Launch(_)
                    | Union::Open(_)
                    | Union::Closed(_)
                    | Union::Ack(false)
                    | Union::Input(_)
            )
        ) {
            return;
        }
        if slot
            .as_ref()
            .is_some_and(|host| !host.running.load(Ordering::Acquire))
        {
            *slot = None;
        }
        if slot.is_none() {
            if !app.list() {
                return;
            }
            match Self::start(tx, login) {
                Ok(host) => *slot = Some(host),
                Err(e) => {
                    log::trace!("RemoteApp worker: {e}");
                    send(tx, packet(0, Union::Closed("Capture unavailable".into())));
                    return;
                }
            }
        }
        if let Some(host) = slot {
            if !host.command(app).await {
                *slot = None;
                send(tx, packet(0, Union::Closed("Capture interrupted".into())));
            }
        }
    }
}

fn list_windows(ctx: Handle, tx: &Sender, mut catalog: AppCatalog, grid: bool) {
    let rc = unsafe { ra_list(ctx, add_window, (&mut catalog as *mut AppCatalog).cast()) };
    let result = if rc == 0 {
        if grid {
            describe_windows(ctx, &mut catalog);
        }
        Union::Catalog(catalog)
    } else {
        log::trace!("RemoteApp window enumeration unavailable");
        Union::Catalog(AppCatalog {
            unavailable: true,
            ..Default::default()
        })
    };
    send(tx, packet(0, result));
}

fn run(
    rx: mpsc::Receiver<RemoteApp>,
    tx: Sender,
    alive: &AtomicBool,
    feedback: mpsc::Receiver<Feedback>,
    mut qos: VideoQoS,
) {
    #[cfg(all(windows, feature = "hwcodec"))]
    if std::env::args().nth(1).as_deref() == Some("--remote-app-worker") {
        // Use the same server capability discovery as the installed desktop client.
        if let Err(err) = crate::ipc::get_hwcodec_config_from_server() {
            log::trace!("RemoteApp hardware codec configuration unavailable: {err}");
        }
    }
    let ctx = Capture(unsafe { ra_create() });
    if ctx.0.is_null() {
        send(
            &tx,
            packet(
                0,
                Union::Closed(
                    if cfg!(windows) {
                        "Windows Graphics Capture is unavailable"
                    } else {
                        "Grant Screen Recording and Accessibility to RustDesk on the Mac"
                    }
                    .into(),
                ),
            ),
        );
        return;
    }
    let mut windows = HashMap::<u32, Window>::new();
    let mut last_list = None::<Instant>;
    let mut pending_list = None;
    let mut scanning = false;
    let mut grid = false;
    let mut launching = None::<(u32, Instant)>;
    let mut last_launch = None::<Instant>;
    let mut poll_at = Instant::now();
    let mut active = 0;
    let mut serial = 0;
    let mut audio_requested = false;
    let mut audio_permitted = false;
    let mut settings = VideoSettings::for_peer(None);
    while alive.load(Ordering::Acquire) && !tx.is_closed() {
        match rx.recv_timeout(Duration::from_millis(if !windows.is_empty() {
            4
        } else if scanning || launching.is_some() {
            50
        } else {
            200
        })) {
            Ok(app) => {
                if !alive.load(Ordering::Acquire) {
                    break;
                }
                let id = app.stream;
                match app.union {
                    Some(Union::List(true)) => pending_list = Some(app),
                    Some(Union::Launch(token)) if id != 0 && !windows.contains_key(&id) => {
                        if launching.is_some()
                            || scanning
                            || windows.len() >= MAX_WINDOWS
                            || last_launch.is_some_and(|t| t.elapsed() < Duration::from_millis(500))
                        {
                            send(
                                &tx,
                                packet(id, Union::Closed("Busy or window limit reached".into())),
                            );
                        } else if unsafe { ra_launch(ctx.0, token) } {
                            let now = Instant::now();
                            launching = Some((id, now));
                            last_launch = Some(now);
                            poll_at = now;
                        } else {
                            send(
                                &tx,
                                packet(
                                    id,
                                    Union::Closed("Cannot start app. Press F5 to refresh".into()),
                                ),
                            );
                        }
                    }
                    Some(Union::Open(wid))
                        if id != 0
                            && !windows.contains_key(&id)
                            && !launching.is_some_and(|(request, _)| request == id) =>
                    {
                        if windows.len() < MAX_WINDOWS && unsafe { ra_open(ctx.0, id, wid) } {
                            if let Ok(window) = Window::new(tx.clone(), settings) {
                                windows.insert(id, window);
                                continue;
                            }
                        }
                        unsafe { ra_close(ctx.0, id) };
                        send(
                            &tx,
                            packet(
                                id,
                                Union::Closed("Window unavailable or already open".into()),
                            ),
                        );
                    }
                    Some(Union::Closed(_)) => {
                        if launching.is_some_and(|(request, _)| request == id) {
                            launching = None;
                            unsafe { ra_cancel(ctx.0) };
                            continue;
                        }
                        windows.remove(&id);
                        unsafe { ra_close(ctx.0, id) };
                    }
                    Some(Union::Ack(false)) => {
                        if let Some(w) = windows.get_mut(&id) {
                            if app.surface == 0 && app.serial > 0 && app.serial <= serial {
                                w.refresh = Some(if app.refresh {
                                    Refresh::Keyframe
                                } else {
                                    Refresh::Fallback
                                });
                                unsafe { ra_retry(ctx.0, id) };
                            }
                        }
                    }
                    Some(Union::Input(input))
                        if windows.contains_key(&id) && input.x <= 65535 && input.y <= 65535 =>
                    {
                        let kind = input.kind.value();
                        if kind == 0 {
                            active = id;
                        }
                        if kind == 1 && id == active {
                            active = 0;
                        }
                        let delivered = match kind {
                            9 if app.surface == 0 => unsafe {
                                ra_resize(ctx.0, id, input.x, input.y)
                            },
                            10 if app.surface == 0 && input.text.len() <= 1024 => {
                                let text: Vec<_> = input.text.encode_utf16().collect();
                                unsafe { ra_text(ctx.0, id, text.as_ptr(), text.len()) }
                            }
                            0..=8 => unsafe {
                                ra_input(
                                    ctx.0,
                                    id,
                                    app.surface,
                                    kind,
                                    input.x,
                                    input.y,
                                    input.code,
                                    input.modifiers,
                                )
                            },
                            _ => false,
                        };
                        if !delivered {
                            // A focus change or a disappearing menu invalidates only this event.
                            log::trace!("RemoteApp input target temporarily unavailable");
                        }
                    }
                    _ => {}
                }
            }
            Err(mpsc::RecvTimeoutError::Disconnected) => break,
            Err(mpsc::RecvTimeoutError::Timeout) => {}
        }
        while let Ok(event) = feedback.try_recv() {
            match event {
                Feedback::Fetched(id, surface, serial) => {
                    if let Some(window) = windows.get_mut(&id) {
                        window.fetched(surface, serial);
                    }
                }
                Feedback::AudioPermission(allowed) => audio_permitted = allowed,
                Feedback::AudioFetched(id) => {
                    if let Some(w) = windows.get_mut(&id) {
                        w.audio_pending = false;
                    }
                }
                Feedback::Delay(ms) => qos.user_network_delay(0, ms),
                Feedback::Outstanding(ms) => qos.user_delay_response_elapsed(0, ms),
            }
        }
        // Coalesce F5 during a scan or launch, but always answer the latest request.
        if !scanning
            && launching.is_none()
            && last_list.map_or(true, |t| t.elapsed() >= Duration::from_millis(500))
        {
            if let Some(app) = pending_list.take() {
                last_list = Some(Instant::now());
                audio_requested = app.include_audio;
                grid = app.include_apps && app.grid_catalog;
                settings = VideoSettings::for_peer(app.decoding.into_option());
                if app.include_apps {
                    scanning = true;
                    unsafe { ra_scan(ctx.0, grid) };
                } else {
                    list_windows(ctx.0, &tx, AppCatalog::new(), app.grid_catalog);
                }
            }
        }
        if scanning {
            let mut catalog = AppCatalog::new();
            if unsafe { ra_apps(ctx.0, add_app, (&mut catalog as *mut AppCatalog).cast()) } {
                scanning = false;
                list_windows(ctx.0, &tx, catalog, grid);
            }
        }
        if windows.is_empty() && launching.is_none() {
            continue;
        }
        unsafe { ra_refresh(ctx.0) };
        if let Some((id, started)) = launching {
            let now = Instant::now();
            if now >= poll_at {
                poll_at = now + Duration::from_millis(100);
                let mut catalog = AppCatalog::new();
                let rc = unsafe {
                    ra_match(ctx.0, add_window, (&mut catalog as *mut AppCatalog).cast())
                };
                let result = match rc {
                    1 => {
                        if grid && catalog.windows.len() > 1 {
                            describe_windows(ctx.0, &mut catalog);
                        }
                        Some(Union::Catalog(catalog))
                    }
                    0 if started.elapsed() < Duration::from_secs(60) => None,
                    0 => Some(Union::Closed(
                        "No shareable window appeared. Press F5 to refresh".into(),
                    )),
                    _ => Some(Union::Closed("App failed to start or exited".into())),
                };
                if let Some(body) = result {
                    unsafe { ra_cancel(ctx.0) };
                    launching = None;
                    send(&tx, packet(id, body));
                }
            }
        }
        // Several windows of the same process share one audio source. Lowest live
        // stream id wins, even if the user changes the keyboard focus.
        let mut sources = [(0u32, 0u32); MAX_WINDOWS];
        if audio_requested && audio_permitted {
            for (slot, &id) in sources.iter_mut().zip(windows.keys()) {
                *slot = (id, unsafe { ra_audio_source(ctx.0, id) });
            }
        }
        windows.retain(|&id, window| {
            window.poll_audio(ctx.0, id, &tx, owns_audio_source(id, &sources));
            if window.poll(
                ctx.0,
                id,
                &tx,
                &mut serial,
                id == active || active == 0,
                &mut qos,
            ) {
                return true;
            }
            unsafe { ra_close(ctx.0, id) };
            send(
                &tx,
                packet(id, Union::Closed("Window closed or capture stopped".into())),
            );
            false
        });
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use base::message_proto::{
        app_input::Kind, supported_decoding::PreferCodec, AppInput, Chroma, CodecAbility, Message,
    };
    use hbb_common::protobuf::Message as _;
    use scrap::{codec::Decoder, CodecFormat, ImageFormat, ImageRgb};

    #[tokio::test]
    async fn remote_app_retries_failed_capture_probes_and_reuses_success() {
        let supported = OnceCell::new();
        assert!(!capture_available(&supported, || async { Ok(false) }).await);
        assert!(capture_available(&supported, || async { Ok(true) }).await);
        assert!(capture_available(&supported, || async { Ok(false) }).await);
    }

    #[cfg(target_os = "macos")]
    #[test]
    fn odd_window_keeps_every_pixel_and_extends_only_the_last_column_and_row() {
        let source = [1u32, 2, 3, 99, 4, 5, 6, 99, 7, 8, 9, 99];
        let mut frame = Frame::default();
        capture(
            (&mut frame as *mut Frame).cast(),
            source.as_ptr().cast(),
            16,
            3,
            3,
            0,
            0,
            1000,
            1000,
        );
        assert_eq!((frame.app.width, frame.app.height), (4, 4));
        let expected = [1u32, 2, 3, 3, 4, 5, 6, 6, 7, 8, 9, 9, 7, 8, 9, 9];
        assert_eq!(frame.bgra, expected.map(u32::to_ne_bytes).concat());
    }

    #[test]
    fn video_corners_match_the_nearest_window_color() {
        let mut frame = [
            0, 0, 0, 0, 10, 20, 30, 255, 90, 70, 50, 255, 45, 35, 25, 128,
        ]
        .repeat(2);
        fill_window_corners(&mut frame, 4, 2);
        assert_eq!(
            frame,
            [10, 20, 30, 255, 10, 20, 30, 255, 90, 70, 50, 255, 90, 70, 50, 255].repeat(2)
        );
    }

    #[tokio::test]
    async fn input_congestion_keeps_the_click_and_its_release_in_order() {
        let (commands, requests) = mpsc::sync_channel(1);
        let host = Host {
            route: Route::Local {
                feedback: mpsc::channel().0,
                commands,
            },
            running: Arc::new(AtomicBool::new(true)),
        };
        let input = |kind: Kind| {
            packet(
                1,
                Union::Input(AppInput {
                    kind: kind.into(),
                    code: 1,
                    ..Default::default()
                }),
            )
        };
        assert!(host.command(input(Kind::DOWN)).await);
        assert!(host.command(input(Kind::MOVE)).await);
        let (sent, first) = hbb_common::tokio::join!(host.command(input(Kind::UP)), async {
            hbb_common::tokio::task::yield_now().await;
            requests.try_recv().unwrap()
        });
        assert!(sent);
        assert_eq!(first, input(Kind::DOWN));
        assert_eq!(requests.try_recv().unwrap(), input(Kind::UP));
    }

    #[tokio::test]
    async fn installed_apps_launch_and_app_audio_require_an_app_only_login() {
        let (tx, _receiver) = hbb_common::tokio::sync::mpsc::unbounded_channel();
        let (commands, requests) = mpsc::sync_channel(4);
        let mut host = Some(Host {
            route: Route::Local {
                feedback: mpsc::channel().0,
                commands,
            },
            running: Arc::new(AtomicBool::new(true)),
        });
        let mut login = LoginRequest::new();
        let mut list = packet(0, Union::List(true));
        list.include_apps = true;
        list.include_audio = true;
        let launch = packet(1, Union::Launch(u64::MAX));
        Host::handle(&mut host, &tx, list.clone(), &login).await;
        Host::handle(&mut host, &tx, launch.clone(), &login).await;
        assert_eq!(requests.try_recv().unwrap(), packet(0, Union::List(true)));
        assert!(requests.try_recv().is_err());

        login.set_remote_app_only(true);
        Host::handle(&mut host, &tx, list, &login).await;
        Host::handle(&mut host, &tx, launch, &login).await;
        let allowed = requests.try_recv().unwrap();
        assert!(allowed.include_apps && allowed.include_audio);
        assert_eq!(requests.try_recv().unwrap().launch(), u64::MAX);
    }

    #[test]
    fn app_audio_follows_one_window_per_process_until_the_last_window_closes() {
        let selected = [(3, 42), (2, 51), (1, 42)];
        assert!(owns_audio_source(1, &selected));
        assert!(owns_audio_source(2, &selected));
        assert!(!owns_audio_source(3, &selected));
        assert!(owns_audio_source(3, &selected[..2]));
        assert!(!owns_audio_source(3, &[(3, 0)]));
        assert!(!owns_audio_source(3, &[]));
    }

    #[test]
    fn application_audio_is_decodable_as_stereo_opus_on_its_own_stream() {
        use magnum_opus::{Channels::Stereo, Decoder as AudioDecoder};
        let mut encoder = AudioEncoder::application().unwrap();
        let mut decoder = AudioDecoder::new(48000, Stereo).unwrap();
        let mut samples = [0.; 960];
        for (i, pair) in samples.chunks_exact_mut(2).enumerate() {
            pair.fill((i as f32 * std::f32::consts::PI / 24.).sin() * 0.5);
        }
        let audio = encoder.application_frame(&samples).unwrap().unwrap();
        let bytes = message(packet(2, Union::Audio(audio)))
            .write_to_bytes()
            .unwrap();
        let msg = Message::parse_from_bytes(&bytes).unwrap();
        assert!(!msg.has_audio_frame());
        let app = msg.remote_app();
        assert_eq!((app.stream, app.surface), (2, 0));
        let mut output = [0.; 960];
        assert_eq!(
            decoder
                .decode_float(&app.audio().data, &mut output, false)
                .unwrap(),
            480
        );
        assert!(output.iter().any(|v| v.abs() > 0.1));
    }

    #[test]
    fn full_chroma_requires_both_preference_and_decoder_support() {
        let mut peer = SupportedDecoding {
            ability_vp9: 1,
            prefer: PreferCodec::VP9.into(),
            i444: Some(CodecAbility {
                vp9: true,
                ..Default::default()
            })
            .into(),
            ..Default::default()
        };
        assert!(!VideoSettings::for_peer(Some(peer.clone())).i444);
        peer.prefer_chroma = Chroma::I444.into();
        assert!(VideoSettings::for_peer(Some(peer.clone())).i444);
        peer.i444 = None.into();
        assert!(!VideoSettings::for_peer(Some(peer)).i444);
    }

    #[test]
    fn still_window_can_refresh_with_or_without_codec_fallback() {
        let mut video = Video::new(VideoSettings {
            format: CodecFormat::VP8,
            i444: false,
        });
        for (i, (w, h, refresh, send)) in [
            (320, 160, None, true),
            (320, 160, None, false),
            (320, 160, Some(Refresh::Keyframe), true),
            (320, 160, None, false),
            (320, 160, Some(Refresh::Fallback), true),
            (160, 320, None, true),
        ]
        .into_iter()
        .enumerate()
        {
            let mut frame = Frame::default();
            frame.app.width = w;
            frame.app.height = h;
            frame.quality = 1.0;
            frame.refresh = refresh;
            frame.bgra = [0, 0, 255, 255].repeat((w * h) as usize);
            assert_eq!(video.encode(&mut frame, i as i64 * 33).unwrap(), send);
            assert_eq!(frame.app.has_video(), send);
            if let Some(refresh) = frame.refresh {
                let encoded = frame.app.video();
                let frames = match refresh {
                    Refresh::Keyframe => encoded.vp8s(),
                    Refresh::Fallback => encoded.vp9s(),
                };
                assert!(frame.app.refresh && frames.frames.iter().any(|f| f.key));
            }
        }
    }

    #[test]
    fn vp9_round_trip_preserves_stream_color_and_resized_dimensions() {
        let mut encoder = Video::new(VideoSettings::for_peer(None));
        let mut decoder = Decoder::new(CodecFormat::VP9, None);
        for (seq, (width, height)) in [(322, 164), (456, 224)].into_iter().enumerate() {
            let mut frame = Frame::default();
            frame.app.stream = 2;
            frame.quality = 1.8;
            frame.app.width = width;
            frame.app.height = height;
            frame.bgra = [0, 0, 255, 255].repeat((width * height) as usize);
            encoder.encode(&mut frame, 10 + seq as i64 * 33).unwrap();
            let wire = message(frame.app).write_to_bytes().unwrap();
            let app = Message::parse_from_bytes(&wire).unwrap().take_remote_app();
            assert_eq!(app.stream, 2);
            let mut image = ImageRgb::new(ImageFormat::ARGB, 1);
            let mut chroma = None;
            assert!(decoder
                .handle_video_frame(
                    app.video().union.as_ref().unwrap(),
                    &mut image,
                    &mut Default::default(),
                    &mut true,
                    &mut chroma
                )
                .unwrap());
            assert_eq!(chroma, Some(Chroma::I420));
            assert_eq!((image.w, image.h), (width as usize, height as usize));
            assert!(image.raw[2] > 230 && image.raw[0] < 25 && image.raw[1] < 25);
        }
    }
}
