pub(crate) mod controller;
pub(crate) mod host;

use base::message_proto::{remote_app::Union, Message, RemoteApp};

const MAX_WINDOWS: usize = 3;
const MAX_POPUPS: usize = 6;
const MAX_PIXELS: usize = 4096 * 2304;

fn packet(stream: u32, body: Union) -> RemoteApp {
    RemoteApp {
        stream,
        union: Some(body),
        ..Default::default()
    }
}

pub(crate) fn message(app: RemoteApp) -> Message {
    let mut msg = Message::new();
    msg.set_remote_app(app);
    msg
}

fn pixels(width: u32, height: u32) -> Option<usize> {
    let count = (width as usize).checked_mul(height as usize)?;
    (width > 0 && height > 0 && width <= 8192 && height <= 8192 && count <= MAX_PIXELS)
        .then_some(count)
}
