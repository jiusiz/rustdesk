use super::{Key, MODIFIERS_STATE};
use crate::ui_session_interface::{InvokeUiSession, Session};
use base::{config::keys::OPTION_SWAP_ALT_META, message_proto::*};
use hbb_common::protobuf::EnumOrUnknown;

impl<T: InvokeUiSession> Session<T> {
    pub(crate) fn swap_alt_meta_enabled(&self) -> bool {
        let lc = self.lc.read().unwrap();
        lc.info.platform == crate::common::PLATFORM_MACOS
            && !lc.allow_swap_key.v
            && lc
                .options
                .get(OPTION_SWAP_ALT_META)
                .is_some_and(|v| v == "Y")
    }
}

// Translate sends text for printable keys. A shortcut needs the physical key instead.
pub(super) fn chord_mode(mode: KeyboardMode, enabled: impl FnOnce() -> bool) -> KeyboardMode {
    if mode == KeyboardMode::Translate {
        let held = {
            let keys = MODIFIERS_STATE.lock().unwrap();
            keys[&Key::Alt] || keys[&Key::MetaLeft]
        };
        if held && enabled() {
            return KeyboardMode::Map;
        }
    }
    mode
}

pub(crate) fn swap_modifiers(modifiers: &mut [EnumOrUnknown<ControlKey>]) {
    if modifiers.is_empty() {
        return;
    }
    // Legacy and mouse events merge both sides into one flag.
    let keys = MODIFIERS_STATE.lock().unwrap();
    for key in modifiers {
        match key.enum_value() {
            Ok(ControlKey::Alt) if !keys[&Key::AltGr] => *key = ControlKey::Meta.into(),
            Ok(ControlKey::Meta) if !keys[&Key::MetaRight] => *key = ControlKey::Alt.into(),
            _ => {}
        }
    }
}

pub(crate) fn swap_key(msg: &mut KeyEvent) {
    swap_modifiers(&mut msg.modifiers);
    match &mut msg.union {
        Some(key_event::Union::ControlKey(key)) => match key.enum_value() {
            Ok(ControlKey::Alt) => *key = ControlKey::Meta.into(),
            Ok(ControlKey::Meta) => *key = ControlKey::Alt.into(),
            _ => {}
        },
        // In Legacy, chr is a character (e.g. '7'), not a macOS keycode.
        Some(key_event::Union::Chr(code))
            if matches!(
                msg.mode.enum_value(),
                Ok(KeyboardMode::Map | KeyboardMode::Translate)
            ) =>
        {
            let target = match rdev::macos_key_from_code(*code as _) {
                Key::Alt => Key::MetaLeft,
                Key::MetaLeft => Key::Alt,
                _ => return,
            };
            if let Some(mapped) = rdev::macos_keycode_from_key(target) {
                *code = mapped as _;
            }
        }
        _ => {}
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{client::Interface, flutter::FlutterHandler};
    use hbb_common::config::PeerConfig;

    fn mac() -> Session<FlutterHandler> {
        let session = Session::<FlutterHandler>::default();
        let mut lc = session.lc.write().unwrap();
        let config = lc.get_config();
        config.info.platform = "Mac OS".into();
        config.allow_swap_key.v = false;
        config
            .options
            .insert(OPTION_SWAP_ALT_META.into(), "Y".into());
        drop(lc);
        session
    }

    #[test]
    fn maps_only_left_modifiers_on_press_and_release() {
        let session = mac();
        for down in [true, false] {
            for mode in [KeyboardMode::Map, KeyboardMode::Translate] {
                for (code, expected) in [(58, 55), (55, 58), (61, 61), (54, 54), (59, 59), (0, 0)] {
                    let mut msg = KeyEvent::new();
                    msg.mode = mode.into();
                    msg.down = down;
                    msg.set_chr(code);
                    session.swap_modifier_key(&mut msg);
                    assert_eq!((msg.chr(), msg.down), (expected, down));
                }
            }
        }
    }

    #[test]
    fn legacy_shortcuts_and_mouse_keep_ctrl_shift_and_text() {
        use ControlKey::*;
        let session = mac();
        let mut msg = KeyEvent::new();
        msg.set_control_key(Alt);
        session.swap_modifier_key(&mut msg);
        assert_eq!(msg.control_key(), Meta);
        msg.set_chr('7' as u32);
        msg.modifiers = vec![Alt.into(), Shift.into(), Control.into()];
        session.swap_modifier_key(&mut msg);
        assert_eq!(msg.chr(), '7' as u32);
        assert_eq!(
            msg.modifiers,
            vec![Meta.into(), Shift.into(), Control.into()]
        );
        let mut mouse = MouseEvent::new();
        mouse.modifiers = vec![Meta.into(), RAlt.into(), RWin.into()];
        session.swap_modifier_mouse(&mut mouse);
        assert_eq!(mouse.modifiers, vec![Alt.into(), RAlt.into(), RWin.into()]);
    }

    #[test]
    fn swaps_are_exclusive_and_saved_only_for_the_selected_mac() {
        let session = mac();
        let id = uuid::Uuid::new_v4().to_string();
        let mut lc = session.lc.write().unwrap();
        lc.initialize(
            id.clone(),
            Default::default(),
            None,
            false,
            None,
            None,
            None,
            "",
        );
        let mut config = PeerConfig::default();
        config.info.platform = "Mac OS".into();
        config.allow_swap_key.v = false;
        lc.save_config(config);
        lc.toggle_option("allow_swap_key".into());
        lc.toggle_option(OPTION_SWAP_ALT_META.into());
        assert!(!lc.load_config().allow_swap_key.v);
        assert_eq!(lc.load_config().options[OPTION_SWAP_ALT_META], "Y");
        lc.get_config().info.platform = "Windows".into();
        drop(lc);
        let mut msg = KeyEvent::new();
        msg.set_control_key(ControlKey::Alt);
        session.swap_modifier_key(&mut msg);
        assert_eq!(msg.control_key(), ControlKey::Alt);
        session
            .lc
            .write()
            .unwrap()
            .toggle_option("allow_swap_key".into());
        let saved = PeerConfig::load(&id);
        PeerConfig::remove(&id);
        assert!(saved.allow_swap_key.v);
        assert!(!saved.options.contains_key(OPTION_SWAP_ALT_META));
    }
}
