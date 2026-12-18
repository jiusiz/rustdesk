// The pipe carries only RemoteApp payloads and local pacing feedback. Login
// credentials, session authentication and desktop messages stay in --server.
use super::{Feedback, Host, LoginRequest, ProbeReport, RemoteApp, Sender, Union};
use base::message_proto::OptionMessage;
use hbb_common::{
    anyhow::{anyhow, Context},
    bail,
    bytes::Bytes,
    bytes_codec::BytesCodec,
    futures::{SinkExt, StreamExt},
    protobuf::Message as _,
    tokio::{
        self,
        io::{AsyncRead, AsyncWrite},
        sync::mpsc,
    },
    tokio_util::codec::Framed,
    ResultType,
};

const COMMAND: u8 = 1;
const FEEDBACK: u8 = 2;
// Includes room for a losslessly compressed BGRA surface and protocol overhead.
const MAX_FRAME: usize = super::super::MAX_PIXELS * 4 + 1024 * 1024;
pub(super) const MAX_CONTROL: usize = 64 * 1024;

pub(super) fn pipe<T: AsyncRead + AsyncWrite>(io: T, limit: usize) -> Framed<T, BytesCodec> {
    let mut codec = BytesCodec::new();
    codec.set_max_packet_length(limit);
    Framed::new(io, codec)
}

pub(super) async fn read_probe<T: AsyncRead + AsyncWrite + Unpin>(
    io: T,
    session: Option<u32>,
) -> ResultType<(Framed<T, BytesCodec>, ProbeReport)> {
    let mut pipe = pipe(io, 1024);
    let data = pipe
        .next()
        .await
        .context("RemoteApp helper exited before probing")??;
    let report: ProbeReport = serde_json::from_slice(&data)?;
    if report.local_system || session.is_none() || report.session != session {
        bail!("Unexpected RemoteApp worker identity or session");
    }
    pipe.codec_mut().set_max_packet_length(MAX_FRAME);
    Ok((pipe, report))
}

pub(super) fn settings(login: &LoginRequest) -> OptionMessage {
    let options = &login.option;
    OptionMessage {
        image_quality: options.image_quality,
        custom_image_quality: options.custom_image_quality,
        custom_fps: options.custom_fps,
        ..Default::default()
    }
}

pub(super) enum Request {
    App(Box<RemoteApp>),
    Feedback(Feedback),
}

impl Request {
    fn encode(self) -> ResultType<Bytes> {
        let mut bytes = Vec::new();
        match self {
            Self::App(app) => {
                bytes.push(COMMAND);
                app.write_to_vec(&mut bytes)?;
            }
            Self::Feedback(event) => {
                bytes.push(FEEDBACK);
                serde_json::to_writer(&mut bytes, &event)?;
            }
        }
        if bytes.len() > MAX_CONTROL {
            bail!("RemoteApp command too large");
        }
        Ok(bytes.into())
    }

    async fn deliver(bytes: &[u8], host: &Host) -> ResultType<()> {
        match bytes.split_first() {
            Some((&COMMAND, data)) => {
                if !host.command(RemoteApp::parse_from_bytes(data)?).await {
                    bail!("RemoteApp capture queue unavailable");
                }
            }
            Some((&FEEDBACK, data)) => host.feedback(serde_json::from_slice(data)?),
            _ => bail!("Unexpected RemoteApp helper request"),
        }
        Ok(())
    }
}

fn response(bytes: &Bytes) -> ResultType<RemoteApp> {
    let app = RemoteApp::parse_from_tokio_bytes(bytes)?;
    match app.union {
        Some(
            Union::Catalog(_)
            | Union::Video(_)
            | Union::Audio(_)
            | Union::Overlay(_)
            | Union::Geometry(_)
            | Union::Removed(_)
            | Union::Closed(_),
        ) => Ok(app),
        _ => bail!("Unexpected RemoteApp helper response"),
    }
}

pub(super) async fn relay<T: AsyncRead + AsyncWrite + Unpin>(
    pipe: Framed<T, BytesCodec>,
    tx: &Sender,
    mut commands: mpsc::Receiver<Request>,
    mut events: mpsc::UnboundedReceiver<Feedback>,
    options: OptionMessage,
) -> ResultType<()> {
    let (mut output, mut input) = pipe.split();
    let write = async {
        output.send(options.write_to_bytes()?.into()).await?;
        loop {
            let cmd = tokio::select! {
                biased;
                event = events.recv() => event.map(Request::Feedback),
                cmd = commands.recv() => cmd,
            };
            let Some(cmd) = cmd else { return Ok(()) };
            output.send(cmd.encode()?).await?;
        }
    };
    let read = async {
        while let Some(bytes) = input.next().await {
            super::send(tx, response(&bytes?.freeze())?);
        }
        Err(anyhow!("RemoteApp user process disconnected"))
    };
    tokio::select! {
        result = write => result,
        result = read => result,
        _ = tx.closed() => Ok(()),
    }
}

pub(super) async fn capture<T: AsyncRead + AsyncWrite + Unpin>(
    mut pipe: Framed<T, BytesCodec>,
) -> ResultType<()> {
    // A probe-only connection ends before the service sends capture settings.
    let Some(first) = pipe.next().await else {
        return Ok(());
    };
    let options = OptionMessage::parse_from_bytes(&first?)?;
    let (tx, mut frames) = mpsc::unbounded_channel();
    let host = Host::local(&tx, super::session_qos(&options))?;
    drop(tx);
    let (mut output, mut input) = pipe.split();
    let read = async {
        while let Some(data) = input.next().await {
            Request::deliver(&data?, &host).await?;
        }
        Ok(())
    };
    let write = async {
        while let Some((_, frame)) = frames.recv().await {
            output
                .send(frame.remote_app().write_to_bytes()?.into())
                .await?;
        }
        Ok(())
    };
    let result = tokio::select! {
        result = read => result,
        result = write => result,
    };
    // Let the capture thread destroy its session and release held keys/buttons
    // before the worker process exits. The parent bounds this shutdown.
    drop(host);
    while frames.recv().await.is_some() {}
    result
}

#[cfg(test)]
mod tests {
    use super::super::{packet, Route};
    use super::*;
    use std::sync::{atomic::AtomicBool, mpsc as local, Arc};

    #[tokio::test]
    async fn service_accepts_only_the_logged_in_users_capture_probe() {
        for (local_system, session) in [(true, 1), (false, 2), (false, 1)] {
            let (service, worker) = tokio::io::duplex(1024);
            let report = ProbeReport {
                session: Some(session),
                local_system,
                probe: super::super::CaptureProbe {
                    supported: 1,
                    ..Default::default()
                },
                available: true,
            };
            pipe(worker, MAX_CONTROL)
                .send(serde_json::to_vec(&report).unwrap().into())
                .await
                .unwrap();
            let result = read_probe(service, Some(1)).await;
            assert_eq!(
                result.is_ok_and(|(_, r)| r.available),
                !local_system && session == 1
            );
        }
    }

    #[tokio::test]
    async fn probe_ends_without_requesting_a_capture_session() {
        let (service, worker) = tokio::io::duplex(128);
        drop(service);
        capture(pipe(worker, MAX_CONTROL)).await.unwrap();
    }

    #[tokio::test]
    async fn helper_relays_app_data_and_feedback_but_not_login_or_desktop_options() {
        let mut login = LoginRequest::new();
        login.password = vec![42; 32].into();
        let mut options = OptionMessage::new();
        options.custom_fps = 45;
        options.custom_image_quality = 80;
        options.block_input = base::message_proto::option_message::BoolOption::Yes.into();
        login.option = Some(options).into();

        let (service, worker) = tokio::io::duplex(256);
        let (out, mut video) = mpsc::unbounded_channel();
        let (tx, rx) = mpsc::channel(4);
        let (local_tx, local_rx) = mpsc::unbounded_channel();
        let task = tokio::spawn(async move {
            relay(
                pipe(service, MAX_FRAME),
                &out,
                rx,
                local_rx,
                settings(&login),
            )
            .await
        });
        let mut worker = pipe(worker, MAX_CONTROL);
        let first = worker.next().await.unwrap().unwrap();
        assert_eq!(
            OptionMessage::parse_from_bytes(&first).unwrap(),
            OptionMessage {
                custom_fps: 45,
                custom_image_quality: 80,
                ..Default::default()
            }
        );

        let (commands, requests) = local::sync_channel(1);
        let (feedback, events) = local::channel();
        let host = Host {
            route: Route::Local { commands, feedback },
            running: Arc::new(AtomicBool::new(true)),
        };
        let list = packet(0, Union::List(true));
        tx.send(Request::App(Box::new(list.clone()))).await.unwrap();
        local_tx.send(Feedback::AudioPermission(false)).unwrap();
        for _ in 0..2 {
            Request::deliver(&worker.next().await.unwrap().unwrap(), &host)
                .await
                .unwrap();
        }
        assert_eq!(requests.try_recv().unwrap(), list);
        assert!(matches!(
            events.try_recv(),
            Ok(Feedback::AudioPermission(false))
        ));

        let mut frame = packet(1, Union::Video(Default::default()));
        frame.serial = 7;
        frame.local_pacing = true;
        worker
            .send(frame.write_to_bytes().unwrap().into())
            .await
            .unwrap();
        let (_, reply) = video.recv().await.unwrap();
        assert_eq!(reply.remote_app(), &frame);
        assert!(!reply.has_video_frame());

        // A helper cannot send controller commands back through the service.
        worker
            .send(list.write_to_bytes().unwrap().into())
            .await
            .unwrap();
        assert!(task.await.unwrap().is_err());
    }
}
