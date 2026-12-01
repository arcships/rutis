//! rutis-host installed with npm (#664, in #666): the process a service
//! manager knows is the launcher, `bin/rutis-host.mjs`, which runs this
//! binary as npm installs it (`@arcships/rutis-host-<platform>`). SIGUSR1
//! to the launcher reaches rutis-host, which reads its configuration again
//! (`systemctl reload` with `ExecReload=/bin/kill -USR1 $MAINPID`), and
//! Node does not open its debugger for it.
//!
//! Unix only: the signals are Unix's.
#![cfg(unix)]

use std::os::unix::fs::PermissionsExt;
use std::path::Path;

use crate::common::process::{signal, Host};
use crate::common::repo;
use serde_json::json;

/// An npm installation in `dir`: the launcher of this checkout and this
/// binary as its platform's package.
fn install(dir: &Path, npm: bool) -> std::path::PathBuf {
    let modules = dir.join("node_modules/@arcships");
    let launcher = modules.join("rutis-host/bin/rutis-host.mjs");
    std::fs::create_dir_all(launcher.parent().unwrap()).unwrap();
    std::fs::copy(repo().join("node/rutis-host/bin/rutis-host.mjs"), &launcher).unwrap();
    // As Node names the platform.
    let os = match std::env::consts::OS {
        "macos" => "darwin",
        os => os,
    };
    let arch = match std::env::consts::ARCH {
        "aarch64" => "arm64",
        "x86_64" => "x64",
        arch => arch,
    };
    let package = modules.join(format!("rutis-host-{os}-{arch}"));
    std::fs::create_dir_all(package.join("bin")).unwrap();
    std::fs::write(
        package.join("package.json"),
        json!({ "name": format!("@arcships/rutis-host-{os}-{arch}") }).to_string(),
    )
    .unwrap();
    std::os::unix::fs::symlink(
        env!("CARGO_BIN_EXE_rutis-host"),
        package.join("bin/rutis-host"),
    )
    .unwrap();
    if npm {
        assert!(std::process::Command::new("sh")
            .arg(repo().join("node/rutis-host/scripts/build-signal-group.sh"))
            .arg(package.join("bin/npm-signal-group.node"))
            .status()
            .unwrap()
            .success());
        let bin = dir.join("node_modules/.bin");
        std::fs::create_dir_all(&bin).unwrap();
        std::os::unix::fs::symlink(&launcher, bin.join("rutis-host")).unwrap();
    }
    launcher
}

/// guarantee: host/reload-config
#[test]
fn sigusr1_to_the_npm_launcher_reloads_the_configuration() {
    let dir = tempfile::tempdir().unwrap();
    let launcher = install(dir.path(), false);
    let file = dir.path().join("rutis.json");
    let config = |rows: serde_json::Value| {
        json!({ "id": "launched", "listen": [{ "name": "local", "address": "127.0.0.1:0" }], "rows": rows })
            .to_string()
    };
    std::fs::write(&file, config(json!([]))).unwrap();
    let mut host = Host::start_through(
        &["node", launcher.to_str().unwrap()],
        &["run", "rutis.json"],
        dir.path(),
    );
    host.wait_line(|line| {
        line.starts_with("rutis-host: listening on local ")
            .then_some(())
    });

    // A dial row to a port nothing listens on: a row that runs, not
    // connected.
    let closed = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
    let address = closed.local_addr().unwrap();
    drop(closed);
    let rows = json!([{ "id": "office", "name": "rutis-host/dial", "config": { "address": format!("ws://{address}/rutis") } }]);
    std::fs::write(&file, config(rows)).unwrap();
    // To the launcher alone, as systemd's `kill -USR1 $MAINPID`.
    signal(&host, libc::SIGUSR1, false);
    host.wait_lines(&[
        "rutis-host: reloaded rutis.json (1 row changed)",
        "office: running",
    ]);

    signal(&host, libc::SIGTERM, false);
    let (status, stderr, output) = host.exit();
    let context = format!("status {status:?}; output: {output:#?}; stderr: {stderr}");
    assert_eq!(status.code(), Some(0), "{context}");
    assert!(!stderr.contains("Debugger listening"), "{context}");
}

/// A service manager can stop the launcher while a Node row is still in apply.
/// guarantee: host/stop-on-signal, host/exit-codes
#[test]
fn sigterm_to_the_launcher_during_a_finite_apply_exits_cleanly() {
    stop_during_apply(Entry::Launcher, Target::Pid, None);
}

/// guarantee: host/stop-on-signal, host/exit-codes
#[test]
fn one_sigterm_to_the_launchers_group_runs_cleanup_once() {
    stop_during_apply(Entry::Launcher, Target::Group, None);
}

/// guarantee: host/stop-on-signal, host/exit-codes
#[test]
fn a_second_sigterm_to_the_launcher_forces_shutdown() {
    stop_during_apply(Entry::Launcher, Target::Pid, Some(Target::Pid));
}

/// guarantee: host/stop-on-signal, host/exit-codes
#[test]
fn a_second_group_sigterm_forces_shutdown() {
    stop_during_apply(Entry::Launcher, Target::Group, Some(Target::Group));
}

// When npm's shell execs the launcher, npm forwards TERM to that PID
// even when both received the same group TERM.
#[test]
fn one_sigterm_to_the_npx_group_runs_cleanup_once() {
    stop_during_apply(Entry::Npx, Target::Group, None);
}

#[test]
fn sigterm_to_the_group_after_stopping_the_launcher_forces_shutdown() {
    stop_during_apply(Entry::Launcher, Target::Pid, Some(Target::Group));
}

/// guarantee: host/stop-on-signal, host/exit-codes
#[test]
fn separate_pid_signals_to_launcher_then_host_force_shutdown() {
    stop_during_apply(Entry::Launcher, Target::Pid, Some(Target::HostPid));
}

/// guarantee: host/stop-on-signal, host/exit-codes
#[test]
fn separate_pid_signals_to_host_then_launcher_force_shutdown() {
    stop_during_apply(Entry::Launcher, Target::HostPid, Some(Target::Pid));
}

#[test]
fn one_sigterm_to_an_npm_script_group_runs_cleanup_once() {
    stop_during_apply(Entry::NpmScript, Target::Group, None);
}

#[test]
fn one_group_sigterm_after_a_group_reload_runs_cleanup_once() {
    stop_during_apply(Entry::Launcher, Target::GroupAfterReload, None);
}

#[test]
fn a_pid_sigterm_after_a_group_sigterm_forces_shutdown() {
    for pid in [Target::Pid, Target::HostPid] {
        stop_during_apply(Entry::Launcher, Target::Group, Some(pid));
    }
}

#[test]
fn separate_pid_signals_through_npm_force_shutdown() {
    for entry in [Entry::Npx, Entry::NpmScript] {
        stop_during_apply(entry, Target::HostPid, Some(Target::Pid));
        stop_during_apply(entry, Target::Pid, Some(Target::HostPid));
    }
}

#[test]
fn a_term_to_the_launcher_after_npms_shell_exits_forces_shutdown() {
    stop_during_apply(Entry::NpxShell, Target::Group, Some(Target::LauncherPid));
}

#[derive(Clone, Copy)]
enum Entry {
    Launcher,
    Npx,
    NpmScript,
    NpxShell,
}

#[derive(Debug, Clone, Copy)]
enum Target {
    Pid,
    HostPid,
    LauncherPid,
    Group,
    GroupAfterReload,
}

fn stop_during_apply(entry: Entry, first: Target, second: Option<Target>) {
    let npm = !matches!(entry, Entry::Launcher);
    let dir = tempfile::tempdir().unwrap();
    let launcher = install(dir.path(), npm);
    std::fs::write(
        dir.path().join("package.json"),
        r#"{ "type": "module", "scripts": { "serve": "rutis-host run" } }"#,
    )
    .unwrap();
    let sdk = rutis_host::config::file_url(&repo().join("node/rutis/src/index.mjs"));
    let plugin = format!(
        r#"
import {{ definePlugin }} from '{sdk}'
import {{ existsSync, appendFileSync }} from 'node:fs'
import {{ setTimeout }} from 'node:timers/promises'
export default definePlugin({{ async apply(ctx, config) {{
    const wait = async () => {{ while (!existsSync(config.release)) await setTimeout(10) }}
    ctx.effect(async () => {{
        if (config.reload) await wait()
        appendFileSync(config.cleanup, 'cleaned\n')
    }})
    console.log('entered apply; host pid ' + process.ppid)
    if (!config.reload) await wait()
}} }})
"#
    );
    let release = dir.path().join("release");
    let cleanup = dir.path().join("cleanup");
    std::fs::write(dir.path().join("plugin.mjs"), plugin).unwrap();
    let config = json!({
        "runtimes": { "node": { "runtime": repo().join("node/rutis-runtime") } },
        "rows": [{ "id": "probe", "name": "./plugin.mjs", "config": { "release": release, "cleanup": cleanup, "reload": matches!(first, Target::GroupAfterReload) } }]
    });
    std::fs::write(dir.path().join("rutis.json"), config.to_string()).unwrap();
    let mut host = if npm {
        let mut command = if matches!(entry, Entry::NpmScript) {
            vec!["npm", "--offline"]
        } else {
            vec!["npx", "--offline", "--no-install"]
        };
        let shell_option;
        if matches!(entry, Entry::NpxShell) || !cfg!(target_os = "macos") {
            let shell = dir.path().join("script-shell");
            let script = if matches!(entry, Entry::NpxShell) {
                // Like dash, the shell remains npm's child and can exit
                // on group TERM without forwarding it to the launcher.
                "#!/bin/sh\n./node_modules/.bin/rutis-host run &\necho $! > launcher-pid\nwait \"$!\"\n"
            } else {
                // Exercise npm's other topology: its child execs the launcher.
                "#!/bin/sh\nexec /bin/sh -c \"exec $2\"\n"
            };
            std::fs::write(&shell, script).unwrap();
            std::fs::set_permissions(&shell, std::fs::Permissions::from_mode(0o755)).unwrap();
            shell_option = format!("--script-shell={}", shell.display());
            command.push(&shell_option);
        }
        if matches!(entry, Entry::NpmScript) {
            Host::start_through(&command, &["run", "serve"], dir.path())
        } else {
            Host::start_through(&command, &["rutis-host", "run"], dir.path())
        }
    } else {
        Host::start_through(&["node", launcher.to_str().unwrap()], &["run"], dir.path())
    };
    let native_pid = host.wait_line(|line| {
        let (_, pid) = line.split_once("entered apply; host pid ")?;
        pid.trim().parse::<i32>().ok()
    });
    if matches!(first, Target::GroupAfterReload) {
        signal(&host, libc::SIGUSR1, true);
        host.wait_line(|line| line.starts_with("rutis-host: reloaded ").then_some(()));
    }
    let send_term = |host: &Host, target: Target| match target {
        Target::Pid => signal(host, libc::SIGTERM, false),
        Target::Group | Target::GroupAfterReload => signal(host, libc::SIGTERM, true),
        Target::LauncherPid => {
            let pid = std::fs::read_to_string(dir.path().join("launcher-pid")).unwrap();
            assert_eq!(
                unsafe { libc::kill(pid.trim().parse().unwrap(), libc::SIGTERM) },
                0
            );
        }
        Target::HostPid => assert_eq!(unsafe { libc::kill(native_pid, libc::SIGTERM) }, 0),
    };
    send_term(&host, first);
    host.wait_line(|line| {
        line.starts_with("rutis-host: SIGTERM: stopping")
            .then_some(())
    });
    if let Some(second) = second {
        send_term(&host, second);
        let (status, stderr, _) = host.exit();
        if !matches!(entry, Entry::NpxShell) {
            assert_eq!(status.code(), Some(2), "{stderr}");
        }
        assert!(
            stderr.contains("SIGTERM: cleanups did not finish"),
            "{first:?} then {second:?}: {stderr}"
        );
        return;
    }
    std::fs::write(release, "").unwrap();
    let (status, stderr, output) = host.exit();
    assert_eq!(status.code(), Some(0), "{stderr}\n{output:?}");
    assert_eq!(std::fs::read_to_string(cleanup).unwrap(), "cleaned\n");
}
