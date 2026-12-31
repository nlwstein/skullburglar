//! What a loader or startup thread does with a panic. A panic ends only its thread, so whatever waits for that thread
//! (the shader screen, a mesh still loading) would wait forever: catch it, log it, and give the waiter an answer.

use std::any::Any;
use std::panic::{AssertUnwindSafe, catch_unwind};
use std::sync::{Mutex, OnceLock};

static ERROR_LOG: OnceLock<fn(&str)> = OnceLock::new();

/// Where `error_log` writes; without one, stderr. The first call wins.
pub fn set_error_log(log: fn(&str)) {
    let _ = ERROR_LOG.set(log);
}

pub fn error_log(message: &str) {
    match ERROR_LOG.get() {
        Some(log) => log(message),
        None => eprintln!("{message}"),
    }
}

/// The text a panic was raised with.
pub fn panic_text(payload: &(dyn Any + Send)) -> &str {
    payload
        .downcast_ref::<&str>()
        .copied()
        .or_else(|| payload.downcast_ref::<String>().map(String::as_str))
        .unwrap_or("no message")
}

/// `work()`, or `fallback()` when it panics. `what` names the work in the log line.
pub fn guarded<T>(what: &str, fallback: impl FnOnce() -> T, work: impl FnOnce() -> T) -> T {
    match catch_unwind(AssertUnwindSafe(work)) {
        Ok(v) => v,
        Err(e) => {
            error_log(&format!("n1ffi: {what} panicked: {}", panic_text(e.as_ref())));
            fallback()
        }
    }
}

/// Test hook: `BOTS_TEST_N1_PANIC=<site>[,<site>...]` panics at the first pass through each named site.
pub fn test_panic(site: &str) {
    static SITES: OnceLock<Mutex<Vec<String>>> = OnceLock::new();
    let sites = SITES.get_or_init(|| {
        let v = std::env::var("BOTS_TEST_N1_PANIC").unwrap_or_default();
        Mutex::new(v.split(',').filter(|s| !s.is_empty()).map(str::to_string).collect())
    });
    let hit = {
        let mut s = sites.lock().unwrap_or_else(|p| p.into_inner());
        s.iter().position(|x| x == site).map(|i| s.remove(i)).is_some()
    };
    if hit {
        panic!("test: BOTS_TEST_N1_PANIC={site}");
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_panic_gives_the_fallback() {
        assert_eq!(guarded("t", || 0, || 7), 7);
        assert_eq!(guarded("t", || 0, || if true { panic!("boom {}", 1) } else { 7 }), 0);
    }

    #[test]
    fn panic_text_reads_both_kinds_of_message() {
        let a = catch_unwind(|| panic!("plain")).unwrap_err();
        let b = catch_unwind(|| panic!("formatted {}", 2)).unwrap_err();
        assert_eq!((panic_text(a.as_ref()), panic_text(b.as_ref())), ("plain", "formatted 2"));
    }
}
