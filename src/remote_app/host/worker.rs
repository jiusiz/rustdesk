// Windows.Graphics.Capture uses per-logon services. Sharing the user's desktop
// and session number is insufficient when --server runs as LocalSystem.
use super::{
    session::{self, Request},
    Feedback, LoginRequest, RemoteApp, Sender, Union,
};
use crate::{ipc, platform, server::terminal_helper::UserToken};
use hbb_common::{
    anyhow::{anyhow, Context},
    bail,
    bytes_codec::BytesCodec,
    futures::SinkExt,
    log, rand,
    tokio::{self, sync::mpsc, task, time::timeout},
    tokio_util::codec::Framed,
    ResultType,
};
use parity_tokio_ipc::{Connection, Incoming};
use std::{
    os::windows::{
        ffi::OsStrExt,
        io::{AsRawHandle, FromRawHandle, OwnedHandle},
    },
    sync::{
        atomic::{AtomicBool, Ordering},
        Arc,
    },
    time::Duration,
};
use windows::{
    core::{PCWSTR, PWSTR},
    Win32::{
        Foundation::{HANDLE, WAIT_TIMEOUT},
        System::{
            Environment::{CreateEnvironmentBlock, DestroyEnvironmentBlock},
            Pipes::GetNamedPipeClientProcessId,
            RemoteDesktop::WTSQueryUserToken,
            Threading::{
                CreateProcessAsUserW, TerminateProcess, WaitForSingleObject, CREATE_NO_WINDOW,
                CREATE_UNICODE_ENVIRONMENT, PROCESS_INFORMATION, STARTUPINFOW,
            },
        },
    },
};

pub(super) const START_TIMEOUT: Duration = Duration::from_secs(5);

fn pipe_name(nonce: u128) -> String {
    format!(r"\\.\pipe\RustDesk-RemoteApp-{nonce:032x}")
}

// Pin the launched process while checking its PID. Dropping the pipe normally
// ends the worker; bound cleanup if it is stuck inside a graphics driver.
struct Worker {
    pid: u32,
    process: Option<OwnedHandle>,
}

impl Drop for Worker {
    fn drop(&mut self) {
        if let Some(handle) = self.process.take() {
            task::spawn_blocking(move || {
                let process = HANDLE(handle.as_raw_handle());
                if unsafe { WaitForSingleObject(process, 1500) } == WAIT_TIMEOUT {
                    if let Err(e) = unsafe { TerminateProcess(process, 1) } {
                        hbb_common::throttled_log!(
                            Duration::from_secs(5),
                            warn,
                            "RemoteApp helper shutdown failed: {e}"
                        );
                    }
                }
            });
        }
    }
}

fn launch() -> ResultType<(Incoming, Worker)> {
    let session = platform::get_current_process_session_id()
        .filter(|&id| id != 0)
        .context("RemoteApp needs an interactive session")?;
    let mut raw = HANDLE::default();
    unsafe { WTSQueryUserToken(session, &mut raw) }.context("WTSQueryUserToken")?;
    let token = unsafe { OwnedHandle::from_raw_handle(raw.0) };
    let nonce = rand::random::<u128>();
    let listener = ipc::session_helper_listener(
        pipe_name(nonce),
        UserToken::new(token.as_raw_handle() as usize),
    )?;

    let exe = std::env::current_exe()?;
    let path: Vec<u16> = exe.as_os_str().encode_wide().chain([0]).collect();
    let mut command: Vec<u16> = format!(
        "\"{}\" --remote-app-worker {} {nonce:032x}",
        exe.display(),
        std::process::id()
    )
    .encode_utf16()
    .chain([0])
    .collect();
    let mut desktop: Vec<u16> = "winsta0\\default".encode_utf16().chain([0]).collect();
    let startup = STARTUPINFOW {
        cb: std::mem::size_of::<STARTUPINFOW>() as u32,
        lpDesktop: PWSTR(desktop.as_mut_ptr()),
        ..Default::default()
    };
    let mut process = PROCESS_INFORMATION::default();
    let mut env = std::ptr::null_mut();
    let user = HANDLE(token.as_raw_handle());
    unsafe {
        CreateEnvironmentBlock(&mut env, Some(user), false).context("CreateEnvironmentBlock")?;
        let result = CreateProcessAsUserW(
            Some(user),
            PCWSTR(path.as_ptr()),
            Some(PWSTR(command.as_mut_ptr())),
            None,
            None,
            false,
            CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
            Some(env),
            PCWSTR::null(),
            &startup,
            &mut process,
        );
        if let Err(err) = DestroyEnvironmentBlock(env) {
            log::trace!("RemoteApp environment cleanup: {err}");
        }
        result.context("CreateProcessAsUserW")?;
        drop(OwnedHandle::from_raw_handle(process.hThread.0));
        Ok((
            listener,
            Worker {
                pid: process.dwProcessId,
                process: Some(OwnedHandle::from_raw_handle(process.hProcess.0)),
            },
        ))
    }
}

async fn connect() -> ResultType<(Framed<Connection, BytesCodec>, Worker, bool)> {
    let (mut listener, worker) = task::spawn_blocking(launch).await??;
    let conn = listener
        .next()
        .await
        .context("RemoteApp listener closed")??;
    drop(listener);
    let mut pid = 0;
    unsafe { GetNamedPipeClientProcessId(HANDLE(conn.as_raw_handle()), &mut pid)? };
    if pid != worker.pid {
        bail!("Unexpected RemoteApp pipe client");
    }
    let (pipe, report) =
        session::read_probe(conn, platform::get_current_process_session_id()).await?;
    Ok((pipe, worker, super::report_probe(pid, report)))
}

pub(super) async fn probe() -> ResultType<bool> {
    let (_pipe, _worker, ok) = connect().await?;
    Ok(ok)
}

pub(super) struct Bridge {
    requests: mpsc::Sender<Request>,
    task: task::JoinHandle<()>,
    feedback: mpsc::UnboundedSender<Feedback>,
}

impl Bridge {
    pub(super) fn start(tx: Sender, login: &LoginRequest, running: Arc<AtomicBool>) -> Self {
        let options = session::settings(login);
        let (requests, rx) = mpsc::channel(128);
        // Local dequeue notices and permission changes must not compete with
        // remote pointer events for space in the bounded input queue.
        let (feedback, events) = mpsc::unbounded_channel();
        let task = tokio::spawn(async move {
            let result: ResultType<()> = async {
                let (pipe, worker, ok) = timeout(START_TIMEOUT, connect()).await??;
                if !ok {
                    bail!("RemoteApp user capture unavailable");
                }
                hbb_common::throttled_log!(
                    Duration::from_secs(5),
                    info,
                    "RemoteApp user worker ready pid={}",
                    worker.pid
                );
                session::relay(pipe, &tx, rx, events, options).await
            }
            .await;
            if !running.swap(false, Ordering::AcqRel) {
                return;
            }
            if let Err(e) = result {
                hbb_common::throttled_log!(
                    Duration::from_secs(5),
                    warn,
                    "RemoteApp user capture failed: {e:#}"
                );
                super::send(
                    &tx,
                    super::packet(0, Union::Closed("Capture unavailable".into())),
                );
            }
        });
        Self {
            requests,
            task,
            feedback,
        }
    }

    pub(super) async fn command(&self, app: RemoteApp, motion: bool) -> bool {
        let request = Request::App(Box::new(app));
        match self.requests.try_send(request) {
            Ok(()) => true,
            Err(mpsc::error::TrySendError::Closed(_)) => false,
            Err(mpsc::error::TrySendError::Full(_)) if motion => true,
            Err(mpsc::error::TrySendError::Full(request)) => {
                self.requests.send(request).await.is_ok()
            }
        }
    }

    pub(super) fn feedback(&self, event: Feedback) {
        if self.feedback.send(event).is_err() {
            log::trace!("RemoteApp worker ended");
        }
    }
}

impl Drop for Bridge {
    fn drop(&mut self) {
        self.task.abort();
    }
}

// Process entry point, before any UI or server runtime starts.
#[tokio::main(flavor = "current_thread")]
pub(crate) async fn worker_main(args: &[String]) -> ResultType<()> {
    let [parent, nonce] = args else {
        bail!("Invalid RemoteApp worker arguments")
    };
    if platform::is_root() {
        bail!("RemoteApp capture requires the logged-in user");
    }
    let conn = ipc::connect_session_helper(
        &pipe_name(u128::from_str_radix(nonce, 16)?),
        parent.parse()?,
    )?;
    let mut pipe = session::pipe(conn, session::MAX_CONTROL);
    let report = task::spawn_blocking(super::probe_windows_capture).await?;
    pipe.send(serde_json::to_vec(&report)?.into()).await?;
    if report.available {
        session::capture(pipe).await?;
    }
    Ok(())
}
