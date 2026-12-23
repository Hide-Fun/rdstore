//! The C caller owns a single opaque reader. No Rust frame calls into R.
//! Every entry point returns a static error string or NULL on success.
#![deny(unsafe_op_in_unsafe_fn)]

mod block;
mod reader;

use reader::Reader;
use std::ffi::{c_char, c_int, CStr};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::{ptr, slice};

type Result<T> = std::result::Result<T, &'static CStr>;

// On any failure the caller drops the reader without resuming it.
fn guarded(f: impl FnOnce() -> Result<()>) -> *const c_char {
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(Ok(())) => ptr::null(),
        Ok(Err(message)) => message.as_ptr(),
        Err(_) => c"Rust reader panicked".as_ptr(),
    }
}

// SAFETY: path is NUL-terminated for this call. The two output pointers
// refer to distinct writable fields in the calling thread's stream.
#[no_mangle]
unsafe extern "C" fn rd_reader_new(
    path: *const c_char,
    blocks: usize,
    workers: c_int,
    out: *mut *mut Reader,
    requested: *mut usize,
) -> *const c_char {
    guarded(|| {
        let directory = block::directory(unsafe { CStr::from_ptr(path) })?;
        let reader = Box::new(Reader::new(directory, blocks, workers as usize)?);
        unsafe {
            *requested = reader.requested();
            *out = Box::into_raw(reader);
        }
        Ok(())
    })
}

// SAFETY: the caller exclusively owns the reader and passes count complete
// keys and disjoint outputs. The previous result has already been consumed.
#[no_mangle]
unsafe extern "C" fn rd_reader_next(
    reader: *mut Reader,
    keys: *const [u8; 64],
    count: usize,
    requested: *mut usize,
    bytes: *mut *const u8,
    size: *mut c_int,
) -> *const c_char {
    guarded(|| {
        let reader = unsafe { &mut *reader };
        let data = reader.next(unsafe { slice::from_raw_parts(keys, count) })?;
        // The buffer stays owned by the reader until the next call or drop.
        unsafe {
            *bytes = data.as_ptr();
            *size = data.len() as c_int;
            *requested = reader.requested();
        }
        Ok(())
    })
}

// SAFETY: cleanup receives the box returned by rd_reader_new exactly once,
// including on R errors and non-local exits.
#[no_mangle]
unsafe extern "C" fn rd_reader_drop(reader: *mut Reader) -> *const c_char {
    guarded(|| {
        drop(unsafe { Box::from_raw(reader) });
        Ok(())
    })
}
