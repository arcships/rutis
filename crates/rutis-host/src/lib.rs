//! The library behind the `rutis-host` binary: reading `rutis.json`, making
//! a plugin project into a configuration, and starting what it names.
//!
//! Applications embedding rutis-loader can rely on [`connect::SpawnPlugin`]
//! and these local runtime launchers: [`languages::node::launcher`],
//! [`languages::python::launcher`], [`languages::go::launcher`],
//! [`languages::swift::launcher`] and [`languages::bun::launcher`].
//! The remaining modules serve the binary and can change with it.
//!
//! ```
//! use std::path::Path;
//! use rutis_host::{connect::SpawnPlugin, languages::{bun, go, node, python, swift}};
//!
//! let project = std::env::current_dir()?.join("app");
//! let packages = project.join("node_modules/@arcships");
//! let binary = project.join("plugin");
//! let _runtimes = [
//!     SpawnPlugin::new("node", node::launcher(&packages.join("rutis-runtime")), project.join("package.json")),
//!     SpawnPlugin::new("py", python::launcher(&project), &project),
//!     SpawnPlugin::new("go", go::launcher(&binary, &project), &project),
//!     SpawnPlugin::new("swift", swift::launcher(&binary, &project), &project),
//!     SpawnPlugin::new("bun", bun::launcher(Path::new("bun"), &packages.join("rutis-bun"), &project), &project),
//! ];
//! # Ok::<(), std::io::Error>(())
//! ```

pub mod call;
pub mod config;
pub mod connect;
pub mod control;
pub mod host;
pub mod install;
mod installer;
pub mod languages;
pub mod new;
pub mod output;
pub mod project;
pub mod restart;
pub mod rows_file;
pub mod status;
pub mod test;

/// The clock the supervision's shuttle models move (#627), built only for
/// the model build (`cargo test` with `--cfg rutis_shuttle`).
#[cfg(all(test, rutis_shuttle))]
mod shuttle;

/// The Rust host guide's examples compile against these crates (#667).
#[cfg(doctest)]
#[doc = include_str!("../../../docs/guide/rust-host.md")]
pub struct RustHostGuide;

/// The English Rust host guide's examples compile against these crates.
#[cfg(doctest)]
#[doc = include_str!("../../../docs/guide/rust-host.en.md")]
pub struct RustHostGuideEn;

/// The open-host guide's examples compile against these crates (#671).
#[cfg(doctest)]
#[doc = include_str!("../../../docs/guide/open-host.md")]
pub struct OpenHostGuide;

/// The English open-host guide's examples compile against these crates.
#[cfg(doctest)]
#[doc = include_str!("../../../docs/guide/open-host.en.md")]
pub struct OpenHostGuideEn;

/// Print a line on stdout in one write, under the locks the runtimes'
/// output is passed on under: no runtime's line lands inside it (#332).
#[macro_export]
macro_rules! outln {
    ($($arg:tt)*) => {
        $crate::output::write_line(
            $crate::output::OutputStream::Stdout,
            &::std::format!($($arg)*),
        )
    };
}

/// [`outln!`] on stderr.
#[macro_export]
macro_rules! errln {
    ($($arg:tt)*) => {
        $crate::output::write_line(
            $crate::output::OutputStream::Stderr,
            &::std::format!($($arg)*),
        )
    };
}
