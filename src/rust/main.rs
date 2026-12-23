//! A session-local block service. Only this process links Rust's runtime.
#![deny(unsafe_op_in_unsafe_fn)]

mod block;
mod reader;
mod worker;
mod writer;

use block::BLOCK;
use reader::Reader;
use std::ffi::{c_int, CStr};
use std::fs::File;
use std::mem::size_of;
use std::os::fd::{AsRawFd, FromRawFd};
use std::panic::{catch_unwind, AssertUnwindSafe};
use writer::{Completion, Writer};

type Result<T> = std::result::Result<T, &'static CStr>;

extern "C" {
    fn rd_map_packet(size: usize) -> *mut Packet;
    fn rd_receive(dir: *mut c_int) -> c_int;
    fn rd_reply() -> c_int;
    fn rd_file_mask(mask: u32);
}

// See ../ipc.h. A request contains up to BATCH blocks and can also drain
// two outstanding replies from each of the eight background workers.
const PROTOCOL: usize = 2;
const BATCH: usize = 16;

#[repr(C)]
struct Packet {
    version: usize,
    packet_size: usize,
    workers: usize,
    length: usize,
    file_mask: usize,
    count: usize,
    used: usize,
    done: usize,
    finished: usize,
    error: [u8; 128],
    keys: [[u8; 64]; 2 * BATCH],
    positions: [usize; BATCH],
    sizes: [usize; BATCH],
    results: [Completion; 2 * BATCH],
    bytes: [u8; 2 * BLOCK],
}

enum Stream {
    Read(Reader, usize),
    // Drop the writer (and join its threads) before closing its directory.
    Write(Writer, File),
}

impl Packet {
    fn read(&mut self, reader: &mut Reader, remaining: &mut usize) -> Result<bool> {
        if self.count > self.keys.len() {
            return Err(c"Invalid Rust read request");
        }
        let mut offset = 0;
        while self.done < BATCH && *remaining != 0 && offset <= BLOCK {
            let end = self.count.min(self.used + reader.requested());
            let block = reader.next(&self.keys[self.used..end])?;
            self.used = end;
            self.bytes[offset..offset + block.len()].copy_from_slice(block);
            self.sizes[self.done] = block.len();
            offset += block.len();
            self.done += 1;
            *remaining -= 1;
            if block.len() > 64 * 1024 {
                break;
            }
        }
        Ok(*remaining == 0)
    }

    fn write(&mut self, writer: &mut Writer, finish: bool) -> Result<bool> {
        if self.count > BATCH {
            return Err(c"Invalid Rust write request");
        }
        let mut inline = finish && writer.can_finish_inline(&self.sizes[..self.count]);
        let mut offset = 0;
        for i in 0..self.count {
            let n = self.sizes[i];
            if !(1..=BLOCK).contains(&n) || offset + n > self.bytes.len() || self.positions[i] == 0
            {
                return Err(c"Invalid block");
            }
            let out = &mut self.results[self.done];
            out.position = 0;
            let bytes = &self.bytes[offset..offset + n];
            if inline {
                inline = writer.try_inline(self.positions[i], bytes, i + 1 == self.count, out)?;
            }
            if !inline {
                writer.push(self.positions[i], bytes, out)?;
            }
            offset += n;
            self.done += usize::from(out.position != 0);
        }
        if finish && !inline {
            // At most BATCH pending completions can remain after the pushes.
            while self.done < self.results.len() {
                let out = &mut self.results[self.done];
                out.position = 0;
                writer.drain(out)?;
                if out.position == 0 {
                    break;
                }
                self.done += 1;
            }
        }
        Ok(finish)
    }

    fn dispatch(
        &mut self,
        stream: &mut Option<Stream>,
        code: u8,
        dir: Option<File>,
    ) -> Result<bool> {
        if let Some(dir) = dir {
            if stream.is_some() {
                return Err(c"Unfinished Rust stream");
            }
            *stream = Some(if code == b'R' {
                Stream::Read(Reader::new(dir, self.length, self.workers)?, self.length)
            } else {
                // No previous workers are running at the start of a stream.
                unsafe { rd_file_mask(self.file_mask as u32) };
                Stream::Write(Writer::new(dir.as_raw_fd(), self.workers)?, dir)
            });
        }
        match (stream, code) {
            (Some(Stream::Read(reader, remaining)), b'R') => self.read(reader, remaining),
            (Some(Stream::Write(writer, _dir)), b'K') => {
                if self.count > self.bytes.len() / 64 {
                    return Err(c"Invalid cached block count");
                }
                // u8 arrays have alignment one. The count was bounded above.
                let keys = unsafe {
                    std::slice::from_raw_parts(self.bytes.as_ptr().cast::<[u8; 64]>(), self.count)
                };
                self.done = usize::from(writer.available(keys)?);
                Ok(false)
            }
            (Some(Stream::Write(writer, _dir)), b'W' | b'F') => self.write(writer, code == b'F'),
            _ => Err(c"Invalid Rust worker request"),
        }
    }

    fn handle(&mut self, stream: &mut Option<Stream>, code: u8, dir: Option<File>) {
        self.used = 0;
        self.done = 0;
        self.error[0] = 0;
        let result = catch_unwind(AssertUnwindSafe(|| self.dispatch(stream, code, dir)))
            .unwrap_or(Err(c"Rust backend panicked"));
        if let Err(message) = result {
            let bytes = message.to_bytes();
            let n = bytes.len().min(self.error.len() - 1);
            self.error[..n].copy_from_slice(&bytes[..n]);
            self.error[n] = 0;
        }
        self.finished = usize::from(result != Ok(false));
        if self.finished != 0 {
            // Acknowledge completion only after all work has stopped.
            *stream = None;
        }
    }
}

fn main() {
    let mode = std::env::args_os().nth(1);
    if mode.as_deref() == Some(std::ffi::OsStr::new("--probe")) {
        return;
    }
    if mode.as_deref() != Some(std::ffi::OsStr::new("--serve")) {
        return;
    }
    // SAFETY: the mapping holds two packets. Each command gives exclusive
    // access to the selected packet until we acknowledge it.
    let packet = unsafe { rd_map_packet(2 * size_of::<Packet>()) };
    if packet.is_null() {
        return;
    }
    let mut stream = None;
    loop {
        let mut fd = -1;
        let code = unsafe { rd_receive(&mut fd) };
        if code == 0 {
            break;
        }
        // A descriptor received via SCM_RIGHTS is owned by this process.
        let dir = (fd >= 0).then(|| unsafe { File::from_raw_fd(fd) });
        let request = unsafe { &mut *packet.add((code >> 7) as usize) };
        if request.version != PROTOCOL || request.packet_size != size_of::<Packet>() {
            break;
        }
        request.handle(&mut stream, code as u8 & 0x7f, dir);
        if unsafe { rd_reply() } == 0 {
            break;
        }
    }
}
