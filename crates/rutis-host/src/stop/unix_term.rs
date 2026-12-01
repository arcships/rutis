//! A group TERM reaches the host directly and may also reach its npm
//! launcher. Separate signals to those two PIDs must both count.
use std::io;
use std::os::unix::process::ExitStatusExt;
use tokio::net::UnixStream;
use tokio::signal::unix::{Signal, SignalKind};

#[derive(Clone, Copy)]
enum Path {
    Host,
    Launcher,
}

#[derive(Clone, Copy)]
enum State {
    Listen,
    Classify(Path),
    Drain(Path),
    SkipLauncherCopy,
}

pub(super) struct Terms {
    host: Option<Signal>,
    launcher: Option<UnixStream>,
    probe: Option<tokio::process::Child>,
    state: State,
}

impl Terms {
    pub(super) fn listen() -> io::Result<Self> {
        let host = super::unix_signal(SignalKind::terminate())?;
        let launcher = launcher_pipe()?;
        let probe = if host.is_some() && launcher.is_some() {
            Some(group_probe()?)
        } else {
            None
        };
        Ok(Self {
            host,
            launcher,
            probe,
            state: State::Listen,
        })
    }

    // Persist each step: run, dev and shutdown can cancel this future and
    // call it again. A second TERM may follow as soon as we print "stopping".
    pub(super) async fn next(&mut self) {
        loop {
            match self.state {
                State::Classify(first) => {
                    let probe = self.probe.as_mut().expect("classifying the first TERM");
                    let group = probe
                        .wait()
                        .await
                        .is_ok_and(|s| s.signal() == Some(libc::SIGTERM));
                    self.probe = None;
                    self.state = State::Listen;
                    if !group {
                        return;
                    }
                    // Drain both guaranteed deliveries before reporting the stop.
                    // Otherwise another TERM to the lagging PID can coalesce
                    // with its still-pending copy of the first signal.
                    self.state = match first {
                        Path::Launcher => State::Drain(Path::Host),
                        Path::Host if launcher_in_group() => State::Drain(Path::Launcher),
                        Path::Host => {
                            // npm's launcher lives in a separate group. Its
                            // shell may exit without forwarding this group TERM.
                            self.state = State::SkipLauncherCopy;
                            return;
                        }
                    };
                }
                State::Drain(path) => {
                    match path {
                        Path::Host => super::recv(&mut self.host).await,
                        Path::Launcher => {
                            read_term(&mut self.launcher).await;
                        }
                    }
                    self.state = State::Listen;
                    return;
                }
                State::Listen | State::SkipLauncherCopy => {
                    let path = tokio::select! {
                        () = super::recv(&mut self.host) => Path::Host,
                        delivered = read_term(&mut self.launcher) => {
                            let Some(byte) = delivered else { continue };
                            if byte == b'F' && matches!(self.state, State::SkipLauncherCopy) {
                                self.state = State::Listen;
                                continue;
                            }
                            Path::Launcher
                        }
                    };
                    if let Some(probe) = &mut self.probe {
                        drop(probe.stdin.take());
                        self.state = State::Classify(path);
                    } else {
                        return;
                    }
                }
            }
        }
    }
}

fn launcher_in_group() -> bool {
    // The launcher is the host's parent. npm moves only the launcher.
    unsafe { libc::getpgid(libc::getppid()) == libc::getpgrp() }
}

// Only a group signal also reaches this process. Keeping the host in the
// caller's process group preserves job control and terminal I/O. The probe
// lives until the first TERM or until the host closes its input on exit.
pub(crate) const GROUP_PROBE: &str = "rutis-host-signal-probe";

fn group_probe() -> std::io::Result<tokio::process::Child> {
    use std::os::unix::process::CommandExt;
    use std::process::{Command, Stdio};
    let mut cmd = Command::new(std::env::current_exe()?);
    // Use the same descriptor isolation as manifest readers, but listen
    // in the host's group. A handed-in channel must never outlive the host.
    rutis_bridge::pipe::isolate_manifest_command(&mut cmd);
    cmd.arg0(GROUP_PROBE)
        .process_group(unsafe { libc::getpgrp() })
        .stdin(Stdio::piped())
        .stdout(Stdio::null())
        .stderr(Stdio::null());
    // SAFETY: signal is async-signal-safe. Ignore reload and other host
    // notifications across exec; TERM alone must leave a signal exit status.
    unsafe {
        cmd.pre_exec(|| {
            for sig in [libc::SIGUSR1, libc::SIGINT, libc::SIGHUP] {
                if libc::signal(sig, libc::SIG_IGN) == libc::SIG_ERR {
                    return Err(std::io::Error::last_os_error());
                }
            }
            if libc::signal(libc::SIGTERM, libc::SIG_DFL) == libc::SIG_ERR {
                return Err(std::io::Error::last_os_error());
            }
            Ok(())
        });
    }
    tokio::process::Command::from(cmd)
        .kill_on_drop(true)
        .spawn()
}

// Node passes its socketpair through exec at a numbered descriptor. Take it
// before starting any runtimes, and keep the descriptor private across exec.
fn launcher_pipe() -> std::io::Result<Option<tokio::net::UnixStream>> {
    use std::os::fd::FromRawFd;
    let Some(value) = std::env::var_os("RUTIS_LAUNCHER_TERM_FD") else {
        return Ok(None);
    };
    std::env::remove_var("RUTIS_LAUNCHER_TERM_FD");
    let invalid = || std::io::Error::other("invalid launcher descriptor");
    let fd = value
        .to_str()
        .and_then(|v| v.parse::<i32>().ok())
        .filter(|&fd| fd >= 3)
        .ok_or_else(invalid)?;
    // An inherited descriptor has FD_CLOEXEC clear. Descriptors opened by
    // Rust or Tokio after exec must never be taken over through this hint.
    if unsafe { libc::fcntl(fd, libc::F_GETFD) } != 0 {
        return Err(invalid());
    }
    if unsafe { libc::fcntl(fd, libc::F_SETFD, libc::FD_CLOEXEC) } < 0 {
        return Err(std::io::Error::last_os_error());
    }
    // SAFETY: the launcher transferred this inherited descriptor to the host.
    let stream = unsafe { std::os::unix::net::UnixStream::from_raw_fd(fd) };
    stream.peer_addr()?;
    stream.set_nonblocking(true)?;
    tokio::net::UnixStream::from_std(stream).map(Some)
}

async fn read_term(stream: &mut Option<UnixStream>) -> Option<u8> {
    use tokio::io::AsyncReadExt;
    if let Some(socket) = stream {
        if let Ok(byte @ (b'T' | b'F')) = socket.read_u8().await {
            return Some(byte);
        }
        *stream = None;
        return None;
    }
    std::future::pending().await
}
