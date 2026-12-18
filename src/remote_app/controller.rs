use super::{message, packet, pixels, Union, MAX_POPUPS, MAX_WINDOWS};
use crate::{
    client::{Data, Interface, MediaData, MediaSender},
    lang::translate,
    ui_session_interface::{InvokeUiSession, Session},
};
use base::{
    config::keys,
    message_proto::{
        app_input, AppCatalog, AppInput, AudioFormat, InstalledApp, KeyEvent, KeyboardMode,
        RemoteApp,
    },
};
use hbb_common::{
    log,
    protobuf::Enum,
    tokio::sync::mpsc::{self, UnboundedSender},
};
use scrap::{codec::Decoder, CodecFormat, ImageFormat, ImageRgb};
use std::{
    collections::{HashMap, HashSet},
    sync::{Arc, Mutex},
    time::Duration,
};

#[repr(C)]
#[derive(Default)]
struct Input {
    stream: u32,
    surface: u32,
    kind: i32,
    x: u32,
    y: u32,
    code: i32,
    modifiers: u32,
}

extern "C" {
    fn ra_win_begin(
        search: *const u16,
        window: *const u16,
        running: *const u16,
        installed: *const u16,
        standalone: bool,
    ) -> bool;
    fn ra_win_end();
    fn ra_win_poll(event: *mut Input) -> bool;
    fn ra_win_catalog(title: *const u16);
    fn ra_win_choice(
        id: u32,
        token: u64,
        name: *const u16,
        title: *const u16,
        icon: *const u8,
        side: u32,
        running: bool,
    );
    fn ra_win_auto(id: u32, title: *const u16, #[cfg(windows)] token: u64);
    fn ra_win_show();
    fn ra_win_fill();
    fn ra_win_geometry(stream: u32, width: u32, height: u32, title: *const u16);
    fn ra_win_options(
        native_keys: bool,
        swap: bool,
        control: bool,
        translate: bool,
        swap_label: *const u16,
        control_label: *const u16,
        translate_label: *const u16,
    );
    fn ra_win_text(out: *mut u16, capacity: usize) -> usize;
    fn ra_win_notice(title: *const u16);
    fn ra_win_activate(stream: u32);
    fn ra_win_open(stream: u32, id: u32) -> bool;
    fn ra_win_close(stream: u32, surface: u32);
    fn ra_win_draw(
        stream: u32,
        surface: u32,
        data: *const u8,
        w: i32,
        h: i32,
        left: i32,
        top: i32,
        dx: i32,
        dy: i32,
    ) -> bool;
}

fn wide(s: &str) -> Vec<u16> {
    s.chars()
        .filter(|c| !c.is_control())
        .take(320)
        .collect::<String>()
        .encode_utf16()
        .chain([0])
        .collect()
}

fn status(text: &str) {
    unsafe { ra_win_catalog(wide(text).as_ptr()) }
}

fn retry_status(reason: &str) {
    let reason = translate(reason.chars().take(320).collect());
    status(&format!(
        "{}  |  F5 {}",
        reason,
        translate("Refresh".into())
    ));
}

fn notice(text: &str) {
    let label = translate(text.chars().take(320).collect());
    unsafe { ra_win_notice(wide(&label).as_ptr()) }
}

struct Choice<'a> {
    window: u32,
    token: u64,
    name: &'a str,
    title: &'a str,
    legacy_icon: &'a [u8],
    grid_icon: &'a [u8],
    running: bool,
}

fn choices(catalog: &AppCatalog, include_apps: bool) -> Vec<Choice<'_>> {
    let apps: Vec<&InstalledApp> = catalog
        .apps
        .iter()
        .filter(|a| a.token != 0)
        .take(512)
        .collect();
    let mut shown = HashSet::new();
    let mut result = Vec::new();
    for window in catalog.windows.iter().filter(|w| w.id != 0).take(256) {
        // Older Mac peers send only "Application — Document".
        let legacy = window
            .title
            .split_once(" — ")
            .map_or(window.title.as_str(), |(name, _)| name);
        let owner = apps.iter().copied().find(|a| {
            if window.app_token != 0 {
                a.token == window.app_token
            } else {
                window.app_name.is_empty() && a.running && a.name == legacy
            }
        });
        if let Some(a) = owner {
            shown.insert(a.token);
        }
        let name = if !window.app_name.is_empty() {
            window.app_name.as_str()
        } else {
            owner.map_or(legacy, |a| a.name.as_str())
        };
        result.push(Choice {
            window: window.id,
            token: 0,
            name,
            title: &window.title,
            legacy_icon: owner.map_or(&[], |a| a.icon_bgra.as_ref()),
            grid_icon: owner.map_or(window.grid_icon.as_ref(), |a| a.grid_icon.as_ref()),
            running: true,
        });
    }
    if include_apps {
        for a in apps.into_iter().filter(|a| !shown.contains(&a.token)) {
            result.push(Choice {
                window: 0,
                token: a.token,
                name: &a.name,
                title: "",
                legacy_icon: &a.icon_bgra,
                grid_icon: &a.grid_icon,
                running: a.running,
            });
        }
    }
    result
}

fn fill_picker(catalog: &AppCatalog, include_apps: bool) {
    for item in choices(catalog, include_apps) {
        let pixels = if item.grid_icon.is_empty() {
            Vec::new()
        } else {
            zstd::bulk::decompress(item.grid_icon, 48 * 48 * 4).unwrap_or_else(|err| {
                log::trace!("Cannot decode RemoteApp icon: {err}");
                Vec::new()
            })
        };
        let (icon, side) = if pixels.len() == 48 * 48 * 4 {
            (pixels.as_ptr(), 48)
        } else if item.legacy_icon.len() == 24 * 24 * 4 {
            (item.legacy_icon.as_ptr(), 24)
        } else {
            (std::ptr::null(), 0)
        };
        unsafe {
            ra_win_choice(
                item.window,
                item.token,
                wide(item.name).as_ptr(),
                wide(item.title).as_ptr(),
                icon,
                side,
                item.running,
            );
        }
    }
    unsafe { ra_win_fill() };
}

fn list_request<T: InvokeUiSession>(session: &Session<T>) -> RemoteApp {
    let mut request = packet(0, Union::List(true));
    let lc = session.lc.read().unwrap();
    request.include_apps = lc.remote_app_only();
    // A Windows taskbar icon also needs the window metadata in desktop sessions.
    request.grid_catalog = request.include_apps || cfg!(windows);
    request.include_audio = request.include_apps && !lc.disable_audio.v;
    // Both native window renderers expect BGRA in system memory.
    request.decoding = Some(Decoder::supported_decodings(
        Some(lc.get_id()),
        false,
        None,
        &lc.mark_unsupported,
    ))
    .into();
    request
}

pub fn list<T: InvokeUiSession>(session: &Session<T>) -> base::message_proto::Message {
    message(list_request(session))
}

fn native_keyboard<T: InvokeUiSession>(session: &Session<T>) -> bool {
    #[cfg(windows)]
    let local = crate::common::PLATFORM_WINDOWS;
    #[cfg(target_os = "macos")]
    let local = crate::common::PLATFORM_MACOS;
    session.lc.read().unwrap().info.platform == local
}

fn sync_options<T: InvokeUiSession>(session: &Session<T>) {
    let native = native_keyboard(session);
    #[cfg(windows)]
    let swap = session.swap_alt_meta_enabled();
    #[cfg(target_os = "macos")]
    let swap = false;
    unsafe {
        ra_win_options(
            native,
            swap,
            !native && session.get_toggle_option("allow_swap_key".into()),
            session.get_keyboard_mode() == "translate",
            wide(&translate("Swap Option and Command keys".into())).as_ptr(),
            wide(&translate("Swap control-command key".into())).as_ptr(),
            wide(&translate("Translate mode".into())).as_ptr(),
        );
    }
}

// DefWindowProc may temporarily run a nested loop while dragging a window.
// Keep at most one missing reference per window, never a backlog of video.
type MissedFrames = Arc<Mutex<HashMap<u32, u64>>>;

pub struct Controller {
    sender: mpsc::Sender<RemoteApp>,
    thread: std::thread::JoinHandle<()>,
    missed: MissedFrames,
}

impl Controller {
    pub fn start<T: InvokeUiSession>(
        session: Session<T>,
        tx: UnboundedSender<Data>,
    ) -> Option<Self> {
        let (sender, rx) = mpsc::channel(8);
        let missed = MissedFrames::default();
        let pending = missed.clone();
        match std::thread::Builder::new()
            .name("remote-app".into())
            .spawn(move || {
                let standalone = session.lc.read().unwrap().remote_app_only();
                if unsafe {
                    ra_win_begin(
                        wide(&translate("Search apps and windows".into())).as_ptr(),
                        wide(&translate("Window".into())).as_ptr(),
                        wide(&translate("Running".into())).as_ptr(),
                        wide(&translate("Installed".into())).as_ptr(),
                        standalone,
                    )
                } {
                    if standalone {
                        status(&translate("Loading apps and windows...".into()));
                    }
                    crate::client::get_hwcodec_config();
                    sync_options(&session);
                    run(&session, &tx, rx, standalone, pending);
                } else {
                    session.on_error("Remote apps are unavailable");
                }
                unsafe { ra_win_end() };
                if standalone && tx.send(Data::Close).is_err() {
                    log::trace!("RemoteApp connection ended");
                }
            }) {
            Ok(thread) => Some(Self {
                sender,
                thread,
                missed,
            }),
            Err(err) => {
                log::warn!("Cannot create RemoteApp thread: {err}");
                None
            }
        }
    }

    pub fn finished(&self) -> bool {
        self.thread.is_finished()
    }

    pub async fn receive(&self, app: RemoteApp) -> bool {
        if app.local_pacing && app.surface == 0 && app.has_video() {
            let mut missed = self.missed.lock().unwrap();
            if missed.contains_key(&app.stream) {
                // Later deltas cannot repair a gap. Let the UI drain the intact prefix.
                return !self.sender.is_closed();
            }
            return match self.sender.try_send(app) {
                Ok(()) => true,
                Err(mpsc::error::TrySendError::Closed(_)) => false,
                Err(mpsc::error::TrySendError::Full(app)) => {
                    if missed.len() < MAX_WINDOWS {
                        missed.insert(app.stream, app.serial);
                    }
                    true
                }
            };
        }
        if app.has_audio() && self.sender.capacity() == 0 {
            return !self.sender.is_closed();
        }
        self.sender.send(app).await.is_ok()
    }
}

struct Window {
    id: u32,
    decoder: Option<Decoder>,
    audio: Option<MediaSender>,
    recovery: Recovery,
    image: ImageRgb,
    popups: HashSet<u32>,
}

#[derive(Clone, Copy, PartialEq)]
enum Recovery {
    Playing,
    Refresh,
    Fallback,
}

enum Draw {
    Presented,
    Buffered,
    LostReference,
    Unavailable,
}

fn request_frame(stream: u32, serial: u64, recovery: Recovery) -> RemoteApp {
    let mut request = packet(stream, Union::Ack(false));
    request.serial = serial;
    request.refresh = recovery == Recovery::Refresh;
    request
}

impl Recovery {
    fn after_draw(&mut self, app: &RemoteApp, result: Draw) -> Option<RemoteApp> {
        match result {
            Draw::Presented => *self = Self::Playing,
            Draw::Buffered => {}
            Draw::LostReference | Draw::Unavailable => {
                // Frames already in flight may depend on the same missing reference.
                // Only a failed decode of fresh output warrants switching codecs.
                *self = match *self {
                    Self::Playing => Self::Refresh,
                    Self::Refresh if app.refresh && matches!(result, Draw::LostReference) => {
                        Self::Fallback
                    }
                    _ => {
                        if app.refresh {
                            hbb_common::throttled_log!(
                                Duration::from_secs(5),
                                warn,
                                "RemoteApp cannot display refreshed stream {}",
                                app.stream
                            );
                        }
                        return None;
                    }
                };
                return Some(request_frame(app.stream, app.serial, *self));
            }
        }
        None
    }
}

impl Window {
    fn receive(&mut self, app: &RemoteApp) -> Option<RemoteApp> {
        let result = self.draw(app);
        if app.surface != 0 {
            if !matches!(result, Draw::Presented) && self.popups.remove(&app.surface) {
                unsafe { ra_win_close(app.stream, app.surface) };
            }
        } else if app.has_video() {
            if let Some(request) = self.recovery.after_draw(app, result) {
                return Some(request);
            }
        }
        if app.local_pacing {
            return None;
        }
        let mut ack = packet(app.stream, Union::Ack(true));
        ack.surface = app.surface;
        ack.serial = app.serial;
        Some(ack)
    }

    fn draw(&mut self, app: &RemoteApp) -> Draw {
        let Some(count) = pixels(app.width, app.height) else {
            return Draw::Unavailable;
        };
        let overlay;
        let data = match app.union.as_ref() {
            Some(Union::Video(video)) if app.surface == 0 => {
                let format = CodecFormat::from(video);
                if format == CodecFormat::Unknown {
                    return Draw::Unavailable;
                }
                if app.refresh || self.decoder.as_ref().map(Decoder::format) != Some(format) {
                    self.decoder = Some(Decoder::new(format, None));
                }
                let (Some(decoder), Some(frame)) = (&mut self.decoder, video.union.as_ref()) else {
                    return Draw::Unavailable;
                };
                match decoder.handle_video_frame(
                    frame,
                    &mut self.image,
                    &mut Default::default(),
                    &mut true,
                    &mut None,
                ) {
                    Ok(true)
                        if self.image.w == app.width as usize
                            && self.image.h == app.height as usize => {}
                    Ok(false) => return Draw::Buffered,
                    _ => return Draw::LostReference,
                }
                &self.image.raw
            }
            Some(Union::Overlay(bytes))
                if app.surface != 0
                    && count <= 2097152
                    && app.left.unsigned_abs() <= 100_000
                    && app.top.unsigned_abs() <= 100_000
                    && (1..=100_000).contains(&app.extent_x)
                    && (1..=100_000).contains(&app.extent_y) =>
            {
                if self.popups.len() >= MAX_POPUPS && !self.popups.contains(&app.surface) {
                    return Draw::Unavailable;
                }
                let Ok(bytes) = zstd::bulk::decompress(bytes, count * 4) else {
                    return Draw::Unavailable;
                };
                if bytes.len() != count * 4 {
                    return Draw::Unavailable;
                }
                self.popups.insert(app.surface);
                overlay = bytes;
                &overlay
            }
            _ => return Draw::Unavailable,
        };
        if data.len() == count * 4
            && unsafe {
                ra_win_draw(
                    app.stream,
                    app.surface,
                    data.as_ptr(),
                    app.width as i32,
                    app.height as i32,
                    app.left,
                    app.top,
                    app.extent_x as i32,
                    app.extent_y as i32,
                )
            }
        {
            Draw::Presented
        } else {
            Draw::Unavailable
        }
    }
}

fn mapped_key<T: InvokeUiSession>(session: &Session<T>, code: i32) -> Option<i32> {
    #[cfg(windows)]
    let mapped = if hbb_common::config::LocalConfig::get_kb_layout_type() == "ISO" {
        rdev::win_scancode_to_macos_iso_code(code as _)?
    } else {
        rdev::win_scancode_to_macos_code(code as _)?
    };
    #[cfg(target_os = "macos")]
    let mapped = rdev::macos_code_to_win_scancode(code as _)?;
    let mut event = KeyEvent::new();
    event.mode = KeyboardMode::Map.into();
    event.set_chr(mapped as u32);
    session.swap_modifier_key(&mut event);
    Some(event.chr() as i32)
}

fn input_codes<T: InvokeUiSession>(session: &Session<T>, event: &Input) -> Option<(i32, u32)> {
    let mut code = event.code;
    if matches!(event.kind, 5 | 13) && session.get_reverse_mouse_wheel() == "Y" {
        code = code.saturating_neg();
    }
    let key = matches!(event.kind, 6 | 7);
    if !key && event.modifiers & !1 == 0 {
        return Some((code, event.modifiers));
    }
    // Like keyboard::_map_keyboard_mode, retain E0 scan codes and Mac key code zero.
    if native_keyboard(session) {
        let flags = event.modifiers;
        // The Win32 viewer distinguishes right Ctrl/Alt/Win. AppInput uses one flag per pair.
        #[cfg(windows)]
        let flags = (flags & 0xf) | ((flags >> 3) & 0xe);
        return Some((code, flags));
    }
    if key {
        code = mapped_key(session, code)?;
    }
    let mut modifiers = event.modifiers & 1;
    // Apply the same per-peer mapping to modifier clicks and held shortcuts.
    #[cfg(windows)]
    for (bit, scan) in [
        (2, 0x1d),
        (4, 0x38),
        (8, 0xe05b),
        (16, 0xe01d),
        (32, 0xe038),
        (64, 0xe05c),
    ] {
        if event.modifiers & bit != 0 {
            modifiers |= match mapped_key(session, scan)? {
                59 | 62 => 2,
                58 | 61 => 4,
                55 | 54 => 8,
                _ => return None,
            };
        }
    }
    #[cfg(target_os = "macos")]
    for (bit, key) in [(2, 59), (4, 58), (8, 55), (16, 62), (32, 61), (64, 54)] {
        if event.modifiers & bit != 0 {
            modifiers |= match mapped_key(session, key)? {
                0x1d | 0xe01d => 2,
                0x38 | 0xe038 => 4,
                0xe05b | 0xe05c => 8,
                _ => return None,
            };
        }
    }
    Some((code, modifiers))
}

fn input<T: InvokeUiSession>(session: &Session<T>, event: Input) -> Option<RemoteApp> {
    let kind = app_input::Kind::from_i32(match event.kind {
        13 => 8,
        14 => 9,
        k => k,
    })?;
    let (code, modifiers) = input_codes(session, &event)?;
    let mut app = packet(
        event.stream,
        Union::Input(AppInput {
            kind: kind.into(),
            x: event.x,
            y: event.y,
            code,
            modifiers,
            ..Default::default()
        }),
    );
    app.surface = event.surface;
    Some(app)
}

fn run<T: InvokeUiSession>(
    session: &Session<T>,
    tx: &UnboundedSender<Data>,
    mut rx: mpsc::Receiver<RemoteApp>,
    standalone: bool,
    missed: MissedFrames,
) {
    let mut windows = HashMap::<u32, Window>::new();
    let mut next = 0u32;
    let mut pending = None;
    let send = |app| tx.send(Data::Message(message(app))).is_ok();
    let restore_picker = |windows: &HashMap<u32, Window>, pending: Option<(u32, u64)>| {
        if standalone && windows.is_empty() && pending.is_none() {
            unsafe { ra_win_show() };
            return send(list_request(session));
        }
        true
    };
    'session: loop {
        if tx.is_closed() {
            break;
        }
        if !*session.server_keyboard_enabled.read().unwrap()
            || session.lc.read().unwrap().view_only.v
        {
            if standalone {
                session.on_error("Remote apps require keyboard and mouse control");
            }
            break;
        }
        let mut event = Input::default();
        for _ in 0..32 {
            if !unsafe { ra_win_poll(&mut event) } {
                break;
            }
            let id = event.stream;
            match event.kind {
                8 | 12 if pending.is_some() => continue,
                8 | 12 => {
                    if event.kind == 8 {
                        if let Some((&stream, _)) = windows.iter().find(|(_, w)| w.id == event.x) {
                            unsafe { ra_win_activate(stream) };
                            continue;
                        }
                    }
                    if windows.len() >= MAX_WINDOWS {
                        notice("Close a window first (maximum 3)");
                        continue;
                    }
                    next = match next.checked_add(1) {
                        Some(id) => id,
                        None => break 'session,
                    };
                    if event.kind == 12 {
                        if !standalone {
                            continue;
                        }
                        let token = u64::from(event.x) | (u64::from(event.y) << 32);
                        if !send(packet(next, Union::Launch(token))) {
                            break 'session;
                        }
                        pending = Some((next, token));
                        notice("Waiting for the app...  |  Esc cancel");
                        continue;
                    }
                    if !unsafe { ra_win_open(next, event.x) } {
                        notice("Cannot open window");
                        continue;
                    }
                    windows.insert(
                        next,
                        Window {
                            id: event.x,
                            decoder: None,
                            audio: None,
                            recovery: Recovery::Playing,
                            image: ImageRgb::new(ImageFormat::ARGB, 1),
                            popups: HashSet::new(),
                        },
                    );
                    if !send(packet(next, Union::Open(event.x))) {
                        break 'session;
                    }
                }
                9 if id == 0 => break 'session,
                9 => {
                    windows.remove(&id);
                    unsafe { ra_win_close(id, 0) };
                    if !send(packet(id, Union::Closed(String::new())))
                        || !restore_picker(&windows, pending)
                    {
                        break 'session;
                    }
                }
                10 => {
                    if let Some((request, _)) = pending.take() {
                        if !send(packet(request, Union::Closed(String::new()))) {
                            break 'session;
                        }
                        notice("Open an app or window  |  F5 refresh");
                    }
                }
                11 if pending.is_none() => {
                    if !send(list_request(session)) {
                        break 'session;
                    }
                }
                15 if windows.contains_key(&id) => {
                    let mut buf = [0u16; 256];
                    let n = unsafe { ra_win_text(buf.as_mut_ptr(), buf.len()) };
                    if n == 0 || n > buf.len() {
                        continue;
                    }
                    if let Ok(text) = String::from_utf16(&buf[..n]) {
                        let app = packet(
                            id,
                            Union::Input(AppInput {
                                kind: app_input::Kind::TEXT.into(),
                                text,
                                ..Default::default()
                            }),
                        );
                        if !send(app) {
                            break 'session;
                        }
                    }
                }
                16..=18 => {
                    match event.kind {
                        16 => session.toggle_option(keys::OPTION_SWAP_ALT_META.into()),
                        17 => session.toggle_option("allow_swap_key".into()),
                        _ => session.save_keyboard_mode(
                            if session.get_keyboard_mode() == "translate" {
                                "map".into()
                            } else {
                                "translate".into()
                            },
                        ),
                    }
                    sync_options(session);
                }
                _ if windows.contains_key(&id) => {
                    if let Some(app) = input(session, std::mem::take(&mut event)) {
                        if !send(app) {
                            break 'session;
                        }
                    }
                }
                _ => {}
            }
        }
        let app = match rx.try_recv() {
            Ok(app) => app,
            Err(mpsc::error::TryRecvError::Empty) => {
                for (id, serial) in missed.lock().unwrap().drain() {
                    if let Some(window) = windows.get_mut(&id) {
                        window.recovery = Recovery::Refresh;
                        if !send(request_frame(id, serial, Recovery::Refresh)) {
                            break 'session;
                        }
                    }
                }
                std::thread::sleep(Duration::from_millis(2));
                continue;
            }
            Err(mpsc::error::TryRecvError::Disconnected) => break,
        };
        let id = app.stream;
        let pending_id = pending.map(|(request, _)| request);
        match &app.union {
            Some(Union::Catalog(catalog)) if id == 0 || pending_id == Some(id) => {
                let launched = id != 0;
                if launched {
                    if let (Some((_, _token)), [w]) = (pending.take(), catalog.windows.as_slice()) {
                        notice("Open an app or window  |  F5 refresh");
                        unsafe {
                            ra_win_auto(
                                w.id,
                                wide(&w.title).as_ptr(),
                                #[cfg(windows)]
                                _token,
                            )
                        };
                        continue;
                    }
                }
                if catalog.unavailable {
                    retry_status("Remote apps are unavailable");
                    continue;
                }
                status(&if launched {
                    translate("Choose a window  |  F5 all apps".into())
                } else if standalone && !catalog.apps.is_empty() {
                    translate("Open an app or window  |  F5 refresh".into())
                } else if catalog.windows.is_empty() {
                    "No available windows".to_owned()
                } else {
                    translate("Choose a window  |  F5 all apps".into())
                });
                fill_picker(catalog, standalone && !launched);
            }
            Some(Union::Closed(reason)) if pending_id == Some(id) => {
                pending = None;
                notice(reason);
            }
            Some(Union::Closed(_)) if id != 0 && !windows.contains_key(&id) => continue,
            Some(Union::Closed(reason)) => {
                if id == 0 {
                    for stream in windows.keys() {
                        unsafe { ra_win_close(*stream, 0) }
                    }
                    windows.clear();
                } else {
                    windows.remove(&id);
                    unsafe { ra_win_close(id, 0) }
                }
                if standalone && id == 0 {
                    // The capture worker ended. F5 can start another one on this login.
                    pending = None;
                    retry_status(reason);
                    continue;
                }
                if !reason.is_empty() {
                    notice(reason);
                }
                if !restore_picker(&windows, pending) {
                    break;
                }
            }
            Some(Union::Audio(_)) if standalone && app.surface == 0 => {
                if session.lc.read().unwrap().disable_audio.v || app.audio().data.len() > 4096 {
                    continue;
                }
                if let Some(window) = windows.get_mut(&id) {
                    let sender = window.audio.get_or_insert_with(|| {
                        let sender = crate::client::start_audio_thread();
                        if sender
                            .send(MediaData::AudioFormat(AudioFormat {
                                sample_rate: 48000,
                                channels: 2,
                                ..Default::default()
                            }))
                            .is_err()
                        {
                            log::trace!("RemoteApp audio output unavailable");
                        }
                        sender
                    });
                    if sender
                        .send(MediaData::AudioFrame(Box::new(app.audio().clone())))
                        .is_err()
                    {
                        window.audio = None;
                    }
                }
            }
            Some(Union::Geometry(g)) if windows.contains_key(&id) => {
                if (1..=16384).contains(&g.width_points) && (1..=16384).contains(&g.height_points) {
                    unsafe {
                        ra_win_geometry(
                            id,
                            g.width_points,
                            g.height_points,
                            wide(&g.title).as_ptr(),
                        )
                    };
                }
            }
            Some(Union::Removed(true)) if app.surface != 0 => {
                if let Some(w) = windows.get_mut(&id) {
                    w.popups.remove(&app.surface);
                    unsafe { ra_win_close(id, app.surface) }
                }
            }
            Some(Union::Video(_) | Union::Overlay(_)) => {
                let Some(window) = windows.get_mut(&id) else {
                    continue;
                };
                if let Some(reply) = window.receive(&app) {
                    if !send(reply) {
                        break;
                    }
                }
            }
            _ => {}
        }
    }
    for id in windows.into_keys() {
        if !send(packet(id, Union::Closed(String::new()))) {
            break;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::flutter::FlutterHandler;

    #[test]
    fn decoder_waits_for_fresh_output_before_requesting_fallback() {
        use base::message_proto::{EncodedVideoFrame, VideoFrame};
        let mut window = Window {
            id: 1,
            decoder: None,
            audio: None,
            recovery: Recovery::Playing,
            image: ImageRgb::new(ImageFormat::ARGB, 1),
            popups: HashSet::new(),
        };
        let mut menu = packet(3, Union::Overlay(vec![0; 4].into()));
        menu.width = 32;
        menu.height = 32;
        menu.extent_x = 100;
        menu.extent_y = 100;
        menu.surface = 1;
        menu.serial = 9;
        let ack = window.receive(&menu).unwrap();
        assert!(ack.ack() && ack.surface == 1 && ack.serial == 9);

        let mut video = packet(3, Union::Video(VideoFrame::new()));
        video.width = 320;
        video.height = 160;
        video.serial = 10;
        video.local_pacing = true;
        video.mut_video().set_vp9s(Default::default());
        assert!(window.receive(&video).is_none());
        video.mut_video().mut_vp9s().frames.push(EncodedVideoFrame {
            data: vec![0; 4].into(),
            ..Default::default()
        });
        let retry = window.receive(&video).unwrap();
        assert!(retry.has_ack() && !retry.ack() && retry.refresh);
        assert_eq!((retry.stream, retry.serial), (3, 10));
        video.serial += 1;
        assert!(window.receive(&video).is_none());
        video.refresh = true;
        let fallback = window.receive(&video).unwrap();
        assert!(fallback.has_ack() && !fallback.ack() && !fallback.refresh);
        assert!(window.receive(&video).is_none());
    }

    #[test]
    fn picker_keeps_documents_and_lists_only_apps_without_windows_below_them() {
        use base::message_proto::AppWindow;
        let mut catalog = AppCatalog::new();
        for (token, name) in [(1, "Alpha"), (2, "Editor"), (3, "Tools")] {
            catalog.apps.push(InstalledApp {
                token,
                name: name.into(),
                running: token != 1,
                ..Default::default()
            });
        }
        for (id, title) in [(41, "Document A"), (42, "Document B")] {
            catalog.windows.push(AppWindow {
                id,
                title: title.into(),
                app_token: 2,
                ..Default::default()
            });
        }
        let rows = choices(&catalog, true);
        assert_eq!(
            rows.iter()
                .map(|c| (c.window, c.token, c.name))
                .collect::<Vec<_>>(),
            [
                (41, 0, "Editor"),
                (42, 0, "Editor"),
                (0, 1, "Alpha"),
                (0, 3, "Tools")
            ]
        );
        assert_eq!(choices(&catalog, false).len(), 2);
    }

    #[test]
    fn same_platform_keeps_native_keys_and_modifier_clicks() {
        let session = Session::<FlutterHandler>::default();
        #[cfg(windows)]
        let (platform, cases) = (
            "Windows",
            [
                (0x1e, 1, 1),
                (0xe01d, 16, 2),
                (0xe038, 32, 4),
                (0xe05c, 64, 8),
                (0xe04d, 2 | 32, 2 | 4),
                (0xe11d45, 0, 0),
                (0x45, 0, 0),
            ],
        );
        #[cfg(target_os = "macos")]
        let (platform, cases) = (
            "Mac OS",
            [(0, 1, 1), (62, 2, 2), (61, 4, 4), (54, 8, 8), (124, 6, 6)],
        );
        {
            let mut lc = session.lc.write().unwrap();
            let config = lc.get_config();
            config.info.platform = platform.into();
            // A previous cross-platform connection may have enabled the swap.
            config.allow_swap_key.v = true;
        }
        for (key, flags, expected) in cases {
            for (kind, code) in [(6, key), (7, key), (3, 1), (4, 1)] {
                let event = Input {
                    stream: 1,
                    kind,
                    code,
                    modifiers: flags,
                    ..Default::default()
                };
                let app = input(&session, event).unwrap();
                assert_eq!((app.input().code, app.input().modifiers), (code, expected));
            }
        }
    }

    #[cfg(target_os = "macos")]
    #[test]
    fn mac_command_maps_to_windows_control_for_both_shortcuts_and_clicks() {
        let session = Session::<FlutterHandler>::default();
        {
            let mut lc = session.lc.write().unwrap();
            let config = lc.get_config();
            config.info.platform = "Windows".into();
            config.allow_swap_key.v = true;
        }
        for (kind, code, mapped) in [(6, 55, 0x1d), (6, 0, 0x1e), (3, 1, 1)] {
            let app = input(
                &session,
                Input {
                    stream: 1,
                    kind,
                    code,
                    modifiers: 8,
                    ..Default::default()
                },
            )
            .unwrap();
            assert_eq!((app.input().code, app.input().modifiers), (mapped, 2));
        }
    }

    #[cfg(windows)]
    use base::config::keys::OPTION_SWAP_ALT_META;

    #[cfg(windows)]
    #[test]
    fn taskbar_shows_the_picker_and_the_remote_window_title_and_icons() {
        use winapi::um::winuser::{FindWindowW, SendMessageW, ICON_BIG, ICON_SMALL, WM_GETICON};

        let label = wide("Editor");
        let name = label.as_ptr();
        let title = wide(&format!("Editor — document {}", std::process::id()));
        let updated = wide(&format!("Editor — renamed {}", std::process::id()));
        let icon = [0u8, 64, 255, 255].repeat(48 * 48);
        unsafe {
            assert!(ra_win_begin(name, name, name, name, true));
            let picker = FindWindowW(
                wide("RustDesk.RemoteApp.Picker.1").as_ptr(),
                wide("RemoteApp").as_ptr(),
            );
            ra_win_choice(7, 0, name, title.as_ptr(), icon.as_ptr(), 48, true);
            let opened = ra_win_open(1, 7);
            let class = wide("RustDesk.RemoteApp.1");
            let window = FindWindowW(class.as_ptr(), title.as_ptr());
            ra_win_geometry(1, 800, 600, updated.as_ptr());
            let renamed = FindWindowW(class.as_ptr(), updated.as_ptr());
            let icons = !window.is_null()
                && [ICON_BIG, ICON_SMALL]
                    .iter()
                    .all(|&size| SendMessageW(window, WM_GETICON, size as _, 0) != 0);
            // An auto-launched window belongs to the selected app, even if names collide.
            ra_win_choice(0, 2, name, name, std::ptr::null(), 0, false);
            ra_win_choice(0, u64::MAX, name, name, icon.as_ptr(), 48, false);
            ra_win_auto(8, title.as_ptr(), u64::MAX);
            let launched = ra_win_open(2, 8);
            let second = FindWindowW(class.as_ptr(), title.as_ptr());
            let launched_icon =
                !second.is_null() && SendMessageW(second, WM_GETICON, ICON_BIG as _, 0) != 0;
            ra_win_end();
            assert!(!picker.is_null());
            assert!(opened && icons);
            assert_eq!(window, renamed);
            assert!(launched && launched_icon);
        }
    }

    #[cfg(windows)]
    #[test]
    fn option_command_swap_applies_to_shortcuts_and_clicks() {
        let session = Session::<FlutterHandler>::default();
        {
            let mut lc = session.lc.write().unwrap();
            let config = lc.get_config();
            config.info.platform = "Mac OS".into();
            config.allow_swap_key.v = false;
            config
                .options
                .insert(OPTION_SWAP_ALT_META.into(), "Y".into());
        }
        for (scan, code, flags, mapped) in
            [(0x38, 55, 4, 8), (0xe05b, 58, 8, 4), (0xe038, 61, 32, 4)]
        {
            let event = Input {
                stream: 2,
                kind: 6,
                code: scan,
                modifiers: flags,
                ..Default::default()
            };
            let key = input(&session, event).unwrap();
            assert_eq!(key.input().code, code);
            assert_eq!(key.input().modifiers, mapped);
            let click = Input {
                stream: 2,
                kind: 3,
                code: 1,
                modifiers: flags,
                ..Default::default()
            };
            assert_eq!(input(&session, click).unwrap().input().modifiers, mapped);
        }
    }
}
