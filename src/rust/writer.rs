//! Stream owned blocks to a bounded set of encoders. R supplies the
//! one-based position because cached keys can bypass this queue entirely.
use crate::block::{Encoder, Key};
use crate::worker::{Worker, DEPTH};
use crate::Result;
use std::collections::VecDeque;
use std::os::fd::RawFd;

const SMALL: usize = 64 * 1024;

#[repr(C)]
pub struct Completion {
    pub position: usize,
    raw: usize,
    added: usize,
    key: Key,
}

impl Completion {
    fn record(
        &mut self,
        position: usize,
        raw: usize,
        key: Key,
        added: Result<usize>,
    ) -> Result<()> {
        // Preserve the offending key even when the storage operation failed.
        self.key = key;
        self.added = added?;
        self.raw = raw;
        self.position = position;
        Ok(())
    }
}

struct Input {
    position: usize,
    bytes: Vec<u8>,
}

enum Job {
    Check(Vec<Key>),
    Write(Input),
}

enum Reply {
    Checked(bool),
    Written(Input, Key, Result<usize>),
}

type WriteWorker = Worker<Job, Reply>;

pub struct Writer {
    dir: RawFd,
    local: Encoder,
    workers: Vec<Option<WriteWorker>>,
    order: VecDeque<usize>,
    cursor: usize,
    recent: [Option<(Key, Vec<u8>)>; 2],
}

impl Writer {
    pub fn new(dir: RawFd, workers: usize) -> Result<Self> {
        if dir < 0 || !(1..=8).contains(&workers) {
            return Err(c"Invalid Rust writer configuration");
        }
        Ok(Self {
            dir,
            local: Encoder::new(),
            workers: (0..workers).map(|_| None).collect(),
            order: VecDeque::with_capacity(workers * DEPTH),
            cursor: 0,
            recent: [None, None],
        })
    }

    fn worker(&mut self, lane: usize) -> Result<&WriteWorker> {
        let worker = &mut self.workers[lane];
        if worker.is_none() {
            let dir = self.dir;
            *worker = Some(WriteWorker::start(move || {
                let mut encoder = Encoder::new();
                move |job| match job {
                    Job::Check(keys) => {
                        Reply::Checked(keys.iter().all(|key| key.present(dir) == Ok(true)))
                    }
                    Job::Write(input) => {
                        let key = Key::hash(&input.bytes);
                        let added = encoder.write(dir, key, &input.bytes);
                        Reply::Written(input, key, added)
                    }
                }
            })?);
        }
        worker.as_ref().ok_or(c"Missing Rust writer thread")
    }

    // Cache preparation precedes serialization. A missing or malformed
    // cached ID is a miss. The regular write path will reconstruct it.
    pub fn available(&mut self, ids: &[[u8; 64]]) -> Result<bool> {
        let width = self.workers.len().min(4);
        if ids.len() < 64 || width == 1 {
            return Ok(ids
                .iter()
                .all(|id| Key::parse(id).and_then(|key| key.present(self.dir)) == Ok(true)));
        }
        let mut valid = true;
        for lane in 0..width {
            let chunk = &ids[lane * ids.len() / width..(lane + 1) * ids.len() / width];
            let mut keys = Vec::new();
            keys.try_reserve_exact(chunk.len())
                .map_err(|_| c"Out of memory")?;
            for id in chunk {
                match Key::parse(id) {
                    Ok(key) => keys.push(key),
                    Err(_) => valid = false,
                }
            }
            self.worker(lane)?.send(Job::Check(keys))?;
        }
        for lane in 0..width {
            let Reply::Checked(ready) = self.worker(lane)?.receive()? else {
                return Err(c"Unexpected Rust writer reply");
            };
            valid &= ready;
        }
        Ok(valid)
    }

    fn submit(&mut self, input: Input) -> Result<()> {
        self.worker(self.cursor)?.send(Job::Write(input))?;
        self.order.push_back(self.cursor);
        self.cursor = (self.cursor + 1) % self.workers.len();
        Ok(())
    }

    fn receive(&mut self, out: &mut Completion) -> Result<Vec<u8>> {
        let lane = self
            .order
            .pop_front()
            .ok_or(c"Missing Rust write request")?;
        let Reply::Written(input, key, added) = self.worker(lane)?.receive()? else {
            return Err(c"Unexpected Rust writer reply");
        };
        out.record(input.position, input.bytes.len(), key, added)?;
        // Keep a completed block from each size class for repeated runs.
        // Hand the displaced buffer back to the producer for the next copy.
        let slot = usize::from(input.bytes.len() >= 32768);
        Ok(self.recent[slot]
            .replace((key, input.bytes))
            .map(|(_, bytes)| bytes)
            .unwrap_or_default())
    }

    // A small final packet can be processed from the borrowed shared buffer
    // if there are no earlier writes in flight.
    pub fn can_finish_inline(&self, sizes: &[usize]) -> bool {
        self.order.is_empty() && sizes.iter().copied().fold(0, usize::saturating_add) <= SMALL
    }

    // Skip a reused prefix (often a short header) without starting workers.
    // As soon as multiple blocks may need publication, keep them parallel.
    pub fn try_inline(
        &mut self,
        position: usize,
        bytes: &[u8],
        last: bool,
        out: &mut Completion,
    ) -> Result<bool> {
        let key = Key::hash(bytes);
        let added = if last || self.workers.len() == 1 {
            self.local.write(self.dir, key, bytes)
        } else {
            match key.present(self.dir) {
                Ok(true) => Ok(0),
                Ok(false) => return Ok(false),
                Err(error) => Err(error),
            }
        };
        out.record(position, bytes.len(), key, added)?;
        Ok(true)
    }

    pub fn push(&mut self, position: usize, bytes: &[u8], out: &mut Completion) -> Result<()> {
        let slot = usize::from(bytes.len() >= 32768);
        if let Some((key, previous)) = &self.recent[slot] {
            if previous == bytes && key.present(self.dir) == Ok(true) {
                return out.record(position, bytes.len(), *key, Ok(0));
            }
        }
        // Apply backpressure before copying. At most two requests per worker
        // can be outstanding, including any replies waiting to be consumed.
        let mut owned = if self.workers.len() == 1 {
            self.recent[slot].take().map(|(_, b)| b).unwrap_or_default()
        } else if self.order.len() == self.workers.len() * DEPTH {
            self.receive(out)?
        } else {
            Vec::new()
        };
        owned.clear();
        owned
            .try_reserve_exact(bytes.len())
            .map_err(|_| c"Out of memory")?;
        owned.extend_from_slice(bytes);
        if self.workers.len() == 1 {
            self.try_inline(position, bytes, true, out)?;
            self.recent[slot] = Some((out.key, owned));
            return Ok(());
        }
        self.submit(Input {
            position,
            bytes: owned,
        })
    }

    pub fn drain(&mut self, out: &mut Completion) -> Result<()> {
        if !self.order.is_empty() {
            self.receive(out)?;
        }
        Ok(())
    }
}
