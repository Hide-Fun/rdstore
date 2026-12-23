//! Per-worker storage and codec state. No R objects or callbacks.
use crate::Result;
use std::ffi::{c_char, c_int, c_uint, c_void, CStr};
use std::fs::File;
use std::io::Read;
use std::os::fd::{AsRawFd, FromRawFd, IntoRawFd, RawFd};
use std::ptr;

pub const BLOCK: usize = 1 << 20;

extern "C" {
    fn rd_reader_openat(dir: c_int, path: *const c_char) -> c_int;
    fn close(fd: c_int) -> c_int;
    fn rd_key(bytes: *const u8, len: usize, key: *mut c_char);
    fn rd_block_status(dir: c_int, name: *const c_char) -> c_int;
    fn rd_publish(
        dir: c_int,
        name: *const c_char,
        data: *const u8,
        len: usize,
        created: *mut c_int,
    ) -> *const c_char;
    fn ZSTD_createCCtx() -> *mut c_void;
    fn ZSTD_freeCCtx(ctx: *mut c_void) -> usize;
    fn ZSTD_compressBound(size: usize) -> usize;
    fn ZSTD_compressCCtx(
        ctx: *mut c_void,
        dst: *mut u8,
        capacity: usize,
        src: *const u8,
        size: usize,
        level: c_int,
    ) -> usize;
    fn ZSTD_createDCtx() -> *mut c_void;
    fn ZSTD_freeDCtx(ctx: *mut c_void) -> usize;
    fn ZSTD_getFrameContentSize(src: *const u8, size: usize) -> u64;
    fn ZSTD_decompressDCtx(
        ctx: *mut c_void,
        dst: *mut u8,
        capacity: usize,
        src: *const u8,
        size: usize,
    ) -> usize;
    fn ZSTD_isError(code: usize) -> c_uint;
}

#[repr(transparent)]
#[derive(Clone, Copy, Eq, PartialEq)]
pub struct Key([u8; 65]);

impl Key {
    pub fn parse(id: &[u8; 64]) -> Result<Self> {
        if !id.iter().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f')) {
            return Err(c"Invalid block ID");
        }
        let mut key = Self([0; 65]);
        key.0[..64].copy_from_slice(id);
        Ok(key)
    }

    pub fn hash(bytes: &[u8]) -> Self {
        let mut key = Self([0; 65]);
        unsafe { rd_key(bytes.as_ptr(), bytes.len(), key.0.as_mut_ptr().cast()) };
        key
    }

    pub fn present(self, dir: RawFd) -> Result<bool> {
        // Parsed and hashed keys always end in NUL. The directory belongs
        // to the stream and stays open until its workers have joined.
        match unsafe { rd_block_status(dir, self.0.as_ptr().cast()) } {
            1 => Ok(true),
            0 => Ok(false),
            -1 => Err(c"Invalid block file"),
            _ => Err(c"Cannot inspect block"),
        }
    }
}

fn open_at(dir: RawFd, path: &CStr) -> Option<File> {
    // The POSIX helper returns a fresh, owned descriptor on success.
    let fd = unsafe { rd_reader_openat(dir, path.as_ptr()) };
    (fd >= 0).then(|| unsafe { File::from_raw_fd(fd) })
}

pub fn directory(path: &CStr) -> Result<File> {
    open_at(-1, path).ok_or(c"Cannot open block directory")
}

// Construct and use the context on a single thread. Only owned byte
// buffers and fixed-size keys pass between the reader and workers.
pub struct Decoder {
    packed: Vec<u8>,
    context: *mut c_void,
}

impl Drop for Decoder {
    fn drop(&mut self) {
        // ZSTD_freeDCtx also accepts a null context.
        unsafe { ZSTD_freeDCtx(self.context) };
    }
}

impl Decoder {
    pub fn new() -> Self {
        Self {
            packed: Vec::new(),
            context: ptr::null_mut(),
        }
    }

    pub fn read(&mut self, dir: &File, key: Key, output: &mut Vec<u8>) -> Result<()> {
        let invalid = c"Missing or oversized block";
        let name = CStr::from_bytes_with_nul(&key.0).map_err(|_| c"Invalid block ID")?;
        let mut file = open_at(dir.as_raw_fd(), name).ok_or(invalid)?;
        let meta = file.metadata().map_err(|_| invalid)?;
        if !meta.is_file() || !(1..=2 * BLOCK as u64).contains(&meta.len()) {
            return Err(invalid);
        }
        let n = meta.len() as usize;
        if self.packed.len() < n {
            self.packed
                .try_reserve_exact(n - self.packed.len())
                .map_err(|_| c"Out of memory")?;
            self.packed.resize(n, 0);
        }
        let bytes = &mut self.packed[..n];
        file.read_exact(bytes).map_err(|_| c"Incomplete read")?;
        // Transfer ownership to close so that a failed close is reported.
        if unsafe { close(file.into_raw_fd()) } != 0 {
            return Err(c"Incomplete read");
        }

        // Bound the output even for frames without a declared content size.
        let size = unsafe { ZSTD_getFrameContentSize(bytes.as_ptr(), n) };
        let capacity = match size {
            u64::MAX => BLOCK,
            1.. if size <= BLOCK as u64 => size as usize,
            _ => return Err(c"Invalid block"),
        };
        if self.context.is_null() {
            self.context = unsafe { ZSTD_createDCtx() };
            if self.context.is_null() {
                return Err(c"Out of memory");
            }
        }
        output.clear();
        output
            .try_reserve_exact(capacity)
            .map_err(|_| c"Out of memory")?;
        // The buffers do not overlap. Only expose bytes initialized by
        // a successful decompression within the reserved capacity.
        let len = unsafe {
            ZSTD_decompressDCtx(
                self.context,
                output.as_mut_ptr(),
                capacity,
                bytes.as_ptr(),
                n,
            )
        };
        if len == 0 || len > capacity || unsafe { ZSTD_isError(len) } != 0 {
            return Err(c"Invalid block");
        }
        unsafe { output.set_len(len) };
        if Key::hash(output) != key {
            return Err(c"Corrupt block");
        }
        Ok(())
    }
}

pub struct Encoder {
    packed: Vec<u8>,
    context: *mut c_void,
}

impl Drop for Encoder {
    fn drop(&mut self) {
        unsafe { ZSTD_freeCCtx(self.context) };
    }
}

impl Encoder {
    pub fn new() -> Self {
        Self {
            packed: Vec::new(),
            context: ptr::null_mut(),
        }
    }

    // Zero added bytes means another snapshot or worker owns this block.
    pub fn write(&mut self, dir: RawFd, key: Key, bytes: &[u8]) -> Result<usize> {
        if key.present(dir)? {
            return Ok(0);
        }
        if self.context.is_null() {
            self.context = unsafe { ZSTD_createCCtx() };
            if self.context.is_null() {
                return Err(c"Out of memory");
            }
        }
        let bound = unsafe { ZSTD_compressBound(bytes.len()) };
        self.packed.clear();
        self.packed
            .try_reserve_exact(bound)
            .map_err(|_| c"Out of memory")?;
        // Match v1's level 3. Only publish bytes initialized by Zstandard.
        let n = unsafe {
            ZSTD_compressCCtx(
                self.context,
                self.packed.as_mut_ptr(),
                bound,
                bytes.as_ptr(),
                bytes.len(),
                3,
            )
        };
        if n == 0 || n > bound || unsafe { ZSTD_isError(n) } != 0 {
            return Err(c"Cannot compress block");
        }
        unsafe { self.packed.set_len(n) };
        let mut created = 0;
        // The shared POSIX primitive installs without replacement and
        // returns NULL or a static, NUL-terminated error literal.
        let error = unsafe {
            rd_publish(
                dir,
                key.0.as_ptr().cast(),
                self.packed.as_ptr(),
                n,
                &mut created,
            )
        };
        if !error.is_null() {
            return Err(unsafe { CStr::from_ptr(error) });
        }
        Ok(if created != 0 { n } else { 0 })
    }
}
