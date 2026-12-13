//! Schema-driven C ABI header, canonical manifest, and Kotlin contract
//! generator and drift checker.

use std::collections::BTreeSet;
use std::fs;
use std::path::Path;

use rutis_ops::envelope::codes;
use rutis_ops::manifest::manifest;

mod render;

use render::{render_c_header, render_kotlin_contract};

const KOTLIN_CONTRACT_REL: &str =
    "kotlin/rutis/rutis-host-ffi/src/main/kotlin/arcships/rutis/host/RutisOpsContract.kt";

pub(crate) const ERROR_CODES: &[(&str, u32)] = &[
    ("INVALID_OP", codes::INVALID_OP),
    ("INVALID_PARAMS", codes::INVALID_PARAMS),
    ("INVALID_HANDLE", codes::INVALID_HANDLE),
    ("MODE_MISMATCH", codes::MODE_MISMATCH),
    ("ABORTED", codes::ABORTED),
    ("CONFIG_INVALID", codes::CONFIG_INVALID),
    ("HOST_START_FAILED", codes::HOST_START_FAILED),
    ("RECONCILE_FAILED", codes::RECONCILE_FAILED),
    ("EDIT_FAILED", codes::EDIT_FAILED),
    ("RELOAD_REFUSED", codes::RELOAD_REFUSED),
    ("SHUTDOWN_TIMEOUT", codes::SHUTDOWN_TIMEOUT),
    ("HOST_CLOSED", codes::HOST_CLOSED),
    ("SERVICE_NOT_FOUND", codes::SERVICE_NOT_FOUND),
    ("NO_METHOD", codes::NO_METHOD),
    ("BAD_ARGUMENT", codes::BAD_ARGUMENT),
    ("REMOTE_THROWN", codes::REMOTE_THROWN),
    ("REENTRANT_CALL", codes::REENTRANT_CALL),
    ("BUFFER_TOO_SMALL", codes::BUFFER_TOO_SMALL),
    ("CHANNEL_CLOSED", codes::CHANNEL_CLOSED),
    ("CHANNEL_REJECTED", codes::CHANNEL_REJECTED),
    ("HANDSHAKE_FAILED", codes::HANDSHAKE_FAILED),
    ("SHM_FAILED", codes::SHM_FAILED),
    ("RECV_TIMEOUT", codes::RECV_TIMEOUT),
    ("INTERNAL_PANIC", codes::INTERNAL_PANIC),
    ("INTERNAL_ERROR", codes::INTERNAL_ERROR),
];

pub(crate) const EXPECTED_C_SYMBOLS: &[&str] = &[
    "rutis_abi_version",
    "rutis_manifest_json",
    "rutis_call",
    "rutis_stream_open",
    "rutis_stream_next",
    "rutis_stream_free",
    "rutis_stream",
    "rutis_channel_send",
    "rutis_channel_send_batch",
    "rutis_channel_recv",
    "rutis_channel_recv_into",
    "rutis_channel_recv_batch",
    "rutis_channel_try_recv_batch",
    "rutis_fast_on_sync",
    "rutis_fast_off",
    "rutis_fast_bail_into",
    "rutis_fast_emit",
    "rutis_fast_service_register",
    "rutis_fast_service_register_methods",
    "rutis_fast_service_unregister",
    "rutis_fast_service_call_into",
    "rutis_abort",
    "rutis_drop",
    "rutis_handle_finalizer",
    "rutis_bytes_alloc",
    "rutis_bytes_alloc_into",
    "rutis_bytes_free",
    "rutis_bytes_free_ptr",
    "rutis_free_string",
    "rutis_error_code",
    "rutis_error_message",
    "rutis_error_json",
    "rutis_error_free",
];

pub fn run(args: &[String]) -> Result<(), String> {
    let check = match args {
        [] => false,
        [flag] if flag == "--check" => true,
        _ => return Err("usage: cargo xtask codegen [--check]".into()),
    };

    let repo = Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../..")
        .canonicalize()
        .map_err(|e| format!("resolve workspace root: {e}"))?;

    let m = manifest();
    let header_path = repo.join("crates/rutis-ffi/include/rutis_ffi.h");
    let manifest_path = repo.join("crates/rutis-ops/manifest.json");
    let kotlin_path = repo.join(KOTLIN_CONTRACT_REL);

    let header_content = render_c_header(&m);
    let manifest_content = format!(
        "{}\n",
        serde_json::to_string_pretty(&m).map_err(|e| e.to_string())?
    );
    let kotlin_content = render_kotlin_contract(&m);
    let symbol_count = verify_c_symbols(&repo, &header_content)?;

    if check {
        verify_file(&header_path, &header_content)?;
        verify_file(&manifest_path, &manifest_content)?;
        verify_file(&kotlin_path, &kotlin_content)?;
        println!(
            "codegen --check: up to date (ops={}, c_symbols={}, errors={}, digest={})",
            m.ops.len(),
            symbol_count,
            ERROR_CODES.len(),
            m.digest
        );
    } else {
        write_if_changed(&header_path, &header_content)?;
        write_if_changed(&manifest_path, &manifest_content)?;
        write_if_changed(&kotlin_path, &kotlin_content)?;
        println!(
            "codegen: synced {}, {}, and {} (ops={}, c_symbols={}, errors={}, digest={})",
            header_path.display(),
            manifest_path.display(),
            kotlin_path.display(),
            m.ops.len(),
            symbol_count,
            ERROR_CODES.len(),
            m.digest
        );
    }
    Ok(())
}

fn verify_file(path: &Path, expected: &str) -> Result<(), String> {
    let actual = fs::read_to_string(path).map_err(|e| {
        format!(
            "{} is missing or unreadable ({e}); run `cargo run -p rutis-xtask -- codegen`",
            path.display()
        )
    })?;
    if actual != expected {
        return Err(format!(
            "{} is out of date with rutis-ops manifest; run `cargo run -p rutis-xtask -- codegen`",
            path.display()
        ));
    }
    Ok(())
}

fn write_if_changed(path: &Path, content: &str) -> Result<(), String> {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent).map_err(|e| format!("{}: {e}", parent.display()))?;
    }
    if fs::read_to_string(path).ok().as_deref() != Some(content) {
        fs::write(path, content).map_err(|e| format!("{}: {e}", path.display()))?;
    }
    Ok(())
}

fn verify_c_symbols(repo: &Path, header_content: &str) -> Result<usize, String> {
    let expected: BTreeSet<String> = EXPECTED_C_SYMBOLS.iter().map(|s| (*s).to_owned()).collect();
    compare_symbol_sets(
        "rutis_ffi.h",
        &extract_c_header_symbols(header_content),
        &expected,
    )?;
    let rust_syms = extract_rust_ffi_exports(&repo.join("crates/rutis-ffi/src"))?;
    compare_symbol_sets("crates/rutis-ffi/src", &rust_syms, &expected)?;
    Ok(expected.len())
}

fn compare_symbol_sets(
    source: &str,
    actual: &BTreeSet<String>,
    expected: &BTreeSet<String>,
) -> Result<(), String> {
    let missing: Vec<&str> = expected.difference(actual).map(String::as_str).collect();
    let extra: Vec<&str> = actual.difference(expected).map(String::as_str).collect();
    if !missing.is_empty() || !extra.is_empty() {
        return Err(format!(
            "C ABI symbol drift in {source}: missing={missing:?}, unexpected={extra:?}"
        ));
    }
    Ok(())
}

fn extract_c_header_symbols(header: &str) -> BTreeSet<String> {
    let mut stripped = String::with_capacity(header.len());
    let (bytes, mut i) = (header.as_bytes(), 0);
    while i < bytes.len() {
        if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'*' {
            i += 2;
            while i + 1 < bytes.len() && !(bytes[i] == b'*' && bytes[i + 1] == b'/') {
                i += 1;
            }
            i = (i + 2).min(bytes.len());
        } else if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'/' {
            while i < bytes.len() && bytes[i] != b'\n' {
                i += 1;
            }
        } else {
            stripped.push(bytes[i] as char);
            i += 1;
        }
    }
    let mut out = BTreeSet::new();
    for line in stripped
        .lines()
        .filter(|l| !l.trim_start().starts_with('#'))
    {
        let (b, mut idx) = (line.as_bytes(), 0);
        while idx < b.len() {
            let boundary = idx == 0 || !(b[idx - 1].is_ascii_alphanumeric() || b[idx - 1] == b'_');
            if boundary && b[idx..].starts_with(b"rutis_") {
                let start = idx;
                while idx < b.len() && (b[idx].is_ascii_alphanumeric() || b[idx] == b'_') {
                    idx += 1;
                }
                let mut look = idx;
                while look < b.len() && b[look].is_ascii_whitespace() {
                    look += 1;
                }
                if look < b.len() && b[look] == b'(' {
                    out.insert(line[start..idx].to_owned());
                }
            } else {
                idx += 1;
            }
        }
    }
    out
}

fn extract_rust_ffi_exports(src_dir: &Path) -> Result<BTreeSet<String>, String> {
    let mut out = BTreeSet::new();
    for entry in fs::read_dir(src_dir).map_err(|e| format!("{}: {e}", src_dir.display()))? {
        let path = entry.map_err(|e| e.to_string())?.path();
        if path.extension().and_then(|e| e.to_str()) != Some("rs") {
            continue;
        }
        for line in fs::read_to_string(&path)
            .map_err(|e| format!("{}: {e}", path.display()))?
            .lines()
        {
            let t = line.trim_start();
            let rest = t
                .strip_prefix("pub unsafe extern \"C\" fn ")
                .or_else(|| t.strip_prefix("pub extern \"C\" fn "));
            if let Some(after) = rest {
                let name: String = after
                    .chars()
                    .take_while(|c| c.is_ascii_alphanumeric() || *c == '_')
                    .collect();
                if !name.is_empty() {
                    out.insert(name);
                }
            }
        }
    }
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn generated_c_header_and_rust_exports_match_expected_symbols() {
        let header = render_c_header(&manifest());
        let repo = Path::new(env!("CARGO_MANIFEST_DIR")).join("../..");
        assert_eq!(
            verify_c_symbols(&repo, &header).unwrap(),
            EXPECTED_C_SYMBOLS.len()
        );
    }

    #[test]
    fn kotlin_contract_contains_digest_ops_errors_and_symbols() {
        let m = manifest();
        let kt = render_kotlin_contract(&m);
        assert!(kt.contains(&format!("const val ABI_VERSION: Int = {}", m.abi_version)));
        assert!(kt.contains(&format!(
            "const val MANIFEST_DIGEST: String = \"{}\"",
            m.digest
        )));
        for op in &m.ops {
            assert!(kt.contains(&format!("\"{}\"", op.name)));
        }
        for (name, val) in ERROR_CODES {
            assert!(kt.contains(&format!("const val ERR_{name}: Int = {val}")));
        }
        for sym in EXPECTED_C_SYMBOLS {
            assert!(kt.contains(&format!("\"{sym}\"")));
        }
    }

    #[test]
    fn symbol_extractor_detects_drift() {
        let broken =
            render_c_header(&manifest()).replace("rutis_channel_send_batch", "rutis_renamed_op");
        let expected: BTreeSet<String> =
            EXPECTED_C_SYMBOLS.iter().map(|s| (*s).to_owned()).collect();
        let err = compare_symbol_sets("broken.h", &extract_c_header_symbols(&broken), &expected)
            .unwrap_err();
        assert!(err.contains("rutis_channel_send_batch") && err.contains("rutis_renamed_op"));
    }
}
