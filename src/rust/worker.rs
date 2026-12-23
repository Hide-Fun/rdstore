//! Bounded, ordered request/reply channels shared by the two storage paths.
use crate::Result;
use std::sync::mpsc::{sync_channel, Receiver, SyncSender};
use std::thread::{self, JoinHandle};

extern "C" {
    fn rd_worker_mask_interrupts() -> std::ffi::c_int;
}

pub const DEPTH: usize = 2;

pub struct Worker<T, U> {
    send: Option<SyncSender<T>>,
    receive: Option<Receiver<U>>,
    handle: Option<JoinHandle<()>>,
}

impl<T: Send + 'static, U: Send + 'static> Worker<T, U> {
    // Construct the codec on its own thread. Its context never has to be Send.
    pub fn start<F: FnMut(T) -> U>(init: impl FnOnce() -> F + Send + 'static) -> Result<Self> {
        let (send, jobs) = sync_channel(DEPTH);
        let (done, receive) = sync_channel(DEPTH);
        let handle = thread::Builder::new()
            .spawn(move || {
                // R handles interrupts on its calling thread.
                if unsafe { rd_worker_mask_interrupts() } != 0 {
                    return;
                }
                let mut run = init();
                while let Ok(request) = jobs.recv() {
                    if done.send(run(request)).is_err() {
                        break;
                    }
                }
            })
            .map_err(|_| c"Cannot start Rust worker")?;
        Ok(Self {
            send: Some(send),
            receive: Some(receive),
            handle: Some(handle),
        })
    }

    pub fn send(&self, request: T) -> Result<()> {
        self.send
            .as_ref()
            .ok_or(c"Missing Rust worker")?
            .send(request)
            .map_err(|_| c"Rust worker failed")
    }

    pub fn receive(&self) -> Result<U> {
        self.receive
            .as_ref()
            .ok_or(c"Missing Rust worker")?
            .recv()
            .map_err(|_| c"Rust worker failed")
    }
}

impl<T, U> Drop for Worker<T, U> {
    fn drop(&mut self) {
        // Disconnect both directions before joining, including on an R exit
        // while the worker is waiting to return a result.
        self.receive.take();
        self.send.take();
        if let Some(handle) = self.handle.take() {
            let _ = handle.join();
        }
    }
}
