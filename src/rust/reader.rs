//! Bounded read-ahead. Each slot owns at most one outstanding request.
use crate::block::{Decoder, Key};
use crate::worker::{Worker, DEPTH};
use crate::Result;
use std::collections::VecDeque;
use std::fs::File;
use std::sync::Arc;

type Request = (Key, Vec<u8>);
type ReadWorker = Worker<Request, Result<Request>>;

#[derive(Default)]
struct Slot {
    key: Option<Key>,
    last: usize,
    ready: Option<Vec<u8>>,
}

pub struct Reader {
    dir: Arc<File>,
    local: Option<Decoder>,
    workers: Vec<Option<ReadWorker>>,
    slots: Vec<Slot>,
    order: VecDeque<usize>,
    scheduled: usize,
    width: usize,
    probe: usize,
}

impl Reader {
    pub fn new(dir: File, count: usize, workers: usize) -> Result<Self> {
        if !(1..=8).contains(&workers) || count == 0 {
            return Err(c"Invalid Rust reader configuration");
        }
        // Match the C reader: short indexes and one-worker reads stay serial.
        let width = if count < 4 { 1 } else { workers.min(count) };
        let probe = if width > 1 && count >= 64 { 8 } else { 0 };
        let slots = (0..width.max(2)).map(|_| Slot::default()).collect();
        Ok(Self {
            dir: Arc::new(dir),
            local: (width == 1).then(Decoder::new),
            workers: (0..width).map(|_| None).collect(),
            slots,
            order: VecDeque::with_capacity(width),
            scheduled: 0,
            width,
            probe,
        })
    }

    pub fn requested(&self) -> usize {
        self.width.saturating_sub(self.order.len())
    }

    fn schedule(&mut self, key: Key) -> Result<usize> {
        // A repeated ID can reference a verified buffer or an in-flight
        // read. An ID still in the window must not be evicted.
        let mut oldest = 0;
        let mut last = usize::MAX;
        for (i, slot) in self.slots.iter_mut().enumerate() {
            if slot.key == Some(key) {
                slot.last = self.scheduled;
                return Ok(i);
            }
            if slot.last < last {
                last = slot.last;
                oldest = i;
            }
        }
        if self.order.contains(&oldest) {
            return Err(c"Invalid Rust read window");
        }
        let slot = &mut self.slots[oldest];
        let mut bytes = slot.ready.take().unwrap_or_default();
        if let Some(decoder) = &mut self.local {
            decoder.read(&self.dir, key, &mut bytes)?;
            slot.ready = Some(bytes);
        } else {
            // A worker receives requests in stream order, even when
            // two slots share it. Results arrive in the same order.
            let lane = oldest % self.workers.len();
            let worker = &mut self.workers[lane];
            if worker.is_none() {
                let dir = Arc::clone(&self.dir);
                *worker = Some(ReadWorker::start(move || {
                    let mut decoder = Decoder::new();
                    move |(key, mut bytes)| {
                        decoder.read(&dir, key, &mut bytes).map(|_| (key, bytes))
                    }
                })?);
            }
            worker
                .as_ref()
                .ok_or(c"Missing Rust reader thread")?
                .send((key, bytes))?;
        }
        slot.key = Some(key);
        slot.last = self.scheduled;
        Ok(oldest)
    }

    pub fn next(&mut self, keys: &[[u8; 64]]) -> Result<&[u8]> {
        if keys.len() > self.requested() {
            return Err(c"Invalid Rust read window");
        }
        for id in keys {
            self.scheduled += 1;
            let index = self.schedule(Key::parse(id)?)?;
            self.order.push_back(index);
        }
        let index = self.order.pop_front().ok_or(c"Missing block ID")?;
        let slot = &mut self.slots[index];
        if slot.ready.is_none() {
            let worker = self.workers[index % self.workers.len()]
                .as_ref()
                .ok_or(c"Missing Rust reader thread")?;
            let (key, bytes) = worker.receive()??;
            if slot.key != Some(key) {
                return Err(c"Unexpected verified block");
            }
            slot.ready = Some(bytes);
        }
        // With many short blocks keep the next request queued while R
        // consumes the previous one. Drain excess work on larger frames.
        let size = slot.ready.as_ref().ok_or(c"Missing verified block")?.len();
        if size > 64 * 1024 {
            self.probe = 0;
            self.width = self.workers.len();
        } else if self.probe != 0 {
            self.probe -= 1;
            if self.probe == 0 {
                self.width *= DEPTH;
                self.slots.resize_with(self.width, Slot::default);
            }
        }
        self.slots[index]
            .ready
            .as_deref()
            .ok_or(c"Missing verified block")
    }
}
