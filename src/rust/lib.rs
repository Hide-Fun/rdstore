//! The C caller owns a single opaque reader or writer. No Rust frame calls into R.
//! Every entry point returns a static error string or NULL on success.
#![deny(unsafe_op_in_unsafe_fn)]

mod block;
mod reader;
mod worker;
mod writer;

use reader::Reader;
use std::ffi::{c_char, c_int, CStr};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::{ptr, slice};
use writer::{Completion, Writer};

type Result<T> = std::result::Result<T, &'static CStr>;

// On any failure the caller drops the stream without resuming it.
fn guarded(f: impl FnOnce() -> Result<()>) -> *const c_char {
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(Ok(())) => ptr::null(),
        Ok(Err(message)) => message.as_ptr(),
        Err(_) => c"Rust backend panicked".as_ptr(),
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

// SAFETY: the C stream owns dir until after rd_writer_drop returns and
// supplies an exclusive output pointer. The writer borrows the descriptor.
#[no_mangle]
unsafe extern "C" fn rd_writer_new(
    dir: c_int,
    workers: c_int,
    out: *mut *mut Writer,
) -> *const c_char {
    guarded(|| {
        let writer = Box::new(Writer::new(dir, workers as usize)?);
        unsafe { *out = Box::into_raw(writer) };
        Ok(())
    })
}

// SAFETY: called exclusively during cache preparation, with count complete
// keys and a distinct writable output. Workers only receive owned copies.
#[no_mangle]
unsafe extern "C" fn rd_writer_available(
    writer: *mut Writer,
    keys: *const [u8; 64],
    count: usize,
    ready: *mut c_int,
) -> *const c_char {
    guarded(|| {
        let writer = unsafe { &mut *writer };
        let available = writer.available(unsafe { slice::from_raw_parts(keys, count) })?;
        unsafe { *ready = c_int::from(available) };
        Ok(())
    })
}

// SAFETY: the writer and zeroed output are exclusive. For a positive
// position the input is valid for this call only. Position zero drains.
#[no_mangle]
unsafe extern "C" fn rd_writer_next(
    writer: *mut Writer,
    position: usize,
    bytes: *const u8,
    size: usize,
    out: *mut Completion,
) -> *const c_char {
    guarded(|| {
        let writer = unsafe { &mut *writer };
        let out = unsafe { &mut *out };
        if position == 0 {
            writer.drain(out)
        } else if bytes.is_null() || !(1..=block::BLOCK).contains(&size) {
            Err(c"Invalid block")
        } else {
            writer.push(position, unsafe { slice::from_raw_parts(bytes, size) }, out)
        }
    })
}

// SAFETY: C calls this once per successfully created stream, even on
// interrupts or errors from R_Serialize. Join all workers before returning.
#[no_mangle]
unsafe extern "C" fn rd_writer_drop(writer: *mut Writer) -> *const c_char {
    guarded(|| {
        drop(unsafe { Box::from_raw(writer) });
        Ok(())
    })
}
