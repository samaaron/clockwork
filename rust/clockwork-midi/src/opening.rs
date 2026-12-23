// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//! Open ports, and the ones still opening.
//!
//! The operating system decides how long a port takes to open. On Windows a
//! paired Bluetooth keyboard that is switched off may never answer, so no port
//! is opened on the thread that asks for it, which is the engine's control
//! thread. Each opens on a thread of its own, and the asking thread waits for
//! at most [`Patience::ask`]: a port that answers is open by the time the
//! verb that enabled it returns, so a client may send to it next. One that
//! takes longer joins the open ports when it answers, and [`Ports::on_late`]
//! says so. At [`Patience::open`] it is given up.

use std::collections::{HashMap, HashSet};
use std::sync::{Arc, Condvar, Mutex};
use std::thread::{self, JoinHandle};
use std::time::Duration;

use clockwork_fence::no_unwind;
use midir::ConnectWait;

/// The two waits for a port to open.
#[derive(Clone, Copy)]
pub(crate) struct Patience {
    /// How long the thread that asks waits, for all it asks for at once.
    pub ask: Duration,
    /// How long the port has.
    pub open: Duration,
}

pub(crate) const DEVICE_PATIENCE: Patience =
    Patience { ask: Duration::from_millis(250), open: Duration::from_secs(10) };

/// Told that a port joined the open ports after its asker stopped waiting.
pub(crate) type OnLate = Arc<dyn Fn() + Send + Sync>;

enum Slot<C> {
    Opening { wait: ConnectWait, id: u64, late: bool },
    Open(C),
}

struct Shared<C> {
    slots: Mutex<HashMap<String, Slot<C>>>,
    changed: Condvar,
}

/// One direction's ports, by normalised name.
pub(crate) struct Ports<C> {
    shared: Arc<Shared<C>>,
    threads: Vec<JoinHandle<()>>,
    on_late: Option<OnLate>,
    patience: Patience,
    next_id: u64,
    closed: bool,
}

impl<C: Send + 'static> Ports<C> {
    pub fn new(patience: Patience) -> Self {
        Ports {
            shared: Arc::new(Shared { slots: Mutex::new(HashMap::new()), changed: Condvar::new() }),
            threads: Vec::new(),
            on_late: None,
            patience,
            next_id: 0,
            closed: false,
        }
    }

    /// Called on the thread that opened the port, with no lock of this held.
    pub fn on_late(&mut self, tell: OnLate) {
        self.on_late = Some(tell);
    }

    pub fn is_open(&self, norm: &str) -> bool {
        matches!(self.shared.slots.lock().unwrap().get(norm), Some(Slot::Open(_)))
    }

    /// Open every one of `norms` that is neither open nor opening, with
    /// `open`, and wait for them as the module says.
    pub fn open_all<F>(&mut self, norms: &[String], open: F)
    where
        F: Fn(&str, &ConnectWait) -> Option<C> + Send + Sync + 'static,
    {
        self.threads.retain(|t| !t.is_finished());
        if self.closed {
            return;
        }
        let open = Arc::new(open);
        let mut asked = Vec::new();
        for norm in norms {
            let wait = ConnectWait::new(self.patience.open);
            let id = self.next_id;
            {
                let mut slots = self.shared.slots.lock().unwrap();
                if slots.contains_key(norm) {
                    continue;
                }
                slots.insert(norm.clone(), Slot::Opening { wait: wait.clone(), id, late: false });
            }
            self.next_id += 1;
            let (shared, open, on_late, name) = (self.shared.clone(), open.clone(), self.on_late.clone(), norm.clone());
            let spawned = thread::Builder::new().name("cw-midi-open".into()).spawn(move || {
                // A panic in the backend is a port that did not open.
                let conn = no_unwind(None, || open(&name, &wait));
                if shared.settle(&name, id, conn) {
                    if let Some(tell) = on_late {
                        tell();
                    }
                }
            });
            match spawned {
                Ok(t) => {
                    self.threads.push(t);
                    asked.push(id);
                }
                Err(_) => {
                    self.shared.slots.lock().unwrap().remove(norm);
                }
            }
        }
        if !asked.is_empty() {
            self.shared.wait_for(&asked, self.patience.ask);
        }
    }

    /// Close the port, or stop it opening.
    pub fn close(&mut self, norm: &str) {
        let slot = self.shared.slots.lock().unwrap().remove(norm);
        if let Some(Slot::Opening { wait, .. }) = slot {
            wait.cancel();
        }
    }

    /// Close every port not in `live`.
    pub fn retain_live(&mut self, live: &HashSet<&str>) {
        let gone: Vec<String> =
            self.shared.slots.lock().unwrap().keys().filter(|k| !live.contains(k.as_str())).cloned().collect();
        for norm in gone {
            self.close(&norm);
        }
    }

    /// Run `f` on the open ports, or on the one named.
    pub fn with_open<R>(&self, f: impl FnOnce(&mut dyn Iterator<Item = (&String, &mut C)>) -> R) -> R {
        let mut slots = self.shared.slots.lock().unwrap();
        f(&mut slots.iter_mut().filter_map(|(k, s)| match s {
            Slot::Open(c) => Some((k, c)),
            Slot::Opening { .. } => None,
        }))
    }

    /// Stop every port that is opening, open no more, and hand back the
    /// threads for the caller to join. A thread may be telling `on_late`, so
    /// join with no lock held that it takes.
    pub fn finish(&mut self) -> Vec<JoinHandle<()>> {
        self.closed = true;
        self.shared.slots.lock().unwrap().retain(|_, slot| match slot {
            Slot::Opening { wait, .. } => {
                wait.cancel();
                false
            }
            Slot::Open(_) => true,
        });
        std::mem::take(&mut self.threads)
    }
}

impl<C> Shared<C> {
    /// The port's opening has ended. True if it is now open and its asker had
    /// stopped waiting. One closed meanwhile, or since asked for again, is
    /// not this one's to keep.
    fn settle(&self, norm: &str, id: u64, conn: Option<C>) -> bool {
        let mut slots = self.slots.lock().unwrap();
        let late = match slots.get(norm) {
            Some(Slot::Opening { id: now, late, .. }) if *now == id => *late,
            _ => {
                drop(slots);   // conn closes with no lock held
                return false;
            }
        };
        let opened = conn.is_some();
        match conn {
            Some(c) => slots.insert(norm.to_string(), Slot::Open(c)),
            None => slots.remove(norm),
        };
        self.changed.notify_all();
        opened && late
    }

    /// Wait until none of `asked` is opening, or `limit`: those still opening
    /// are then late.
    fn wait_for(&self, asked: &[u64], limit: Duration) {
        let opening = |s: &Slot<C>| matches!(s, Slot::Opening { id, .. } if asked.contains(id));
        let (mut slots, _) = self
            .changed
            .wait_timeout_while(self.slots.lock().unwrap(), limit, |slots| slots.values().any(opening))
            .unwrap();
        for slot in slots.values_mut() {
            if let Slot::Opening { id, late, .. } = slot {
                *late |= asked.contains(id);
            }
        }
    }
}

impl<C> Drop for Ports<C> {
    fn drop(&mut self) {
        for slot in self.shared.slots.lock().unwrap().values() {
            if let Slot::Opening { wait, .. } = slot {
                wait.cancel();
            }
        }
        for t in self.threads.drain(..) {
            let _ = t.join();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::mpsc;

    // Stops a run that hangs; no verdict depends on how long it is.
    const GUARD: Duration = Duration::from_secs(60);
    const AT_ONCE: Patience = Patience { ask: Duration::ZERO, open: GUARD };
    const PATIENT: Patience = Patience { ask: GUARD, open: GUARD };

    fn names(of: &[&str]) -> Vec<String> {
        of.iter().map(ToString::to_string).collect()
    }

    // As a Bluetooth keyboard that is switched off: nothing completes the wait.
    fn never_answers(_: &str, wait: &ConnectWait) -> Option<u32> {
        wait.wait().then_some(0)
    }

    #[test]
    fn a_port_that_answers_is_open_when_the_ask_returns() {
        let mut ports = Ports::new(PATIENT);
        ports.open_all(&names(&["a", "b"]), |_, _| Some(1u32));
        assert!(ports.is_open("a") && ports.is_open("b"));
    }

    #[test]
    fn a_port_that_never_answers_holds_up_neither_its_asker_nor_the_other_ports() {
        let mut ports = Ports::new(AT_ONCE);
        ports.open_all(&names(&["asleep"]), never_answers);
        assert!(!ports.is_open("asleep"));
        ports.patience = PATIENT;
        ports.open_all(&names(&["asleep", "awake"]), |_, _| Some(1u32));
        assert!(ports.is_open("awake"));
        assert!(!ports.is_open("asleep"), "still opening, and not asked for twice");
        for t in ports.finish() {
            t.join().unwrap();
        }
    }

    #[test]
    fn a_port_given_up_is_not_open_and_can_be_asked_for_again() {
        let mut ports = Ports::new(Patience { ask: GUARD, open: Duration::ZERO });
        let (tx, rx) = mpsc::channel();
        ports.open_all(&names(&["a"]), move |n, wait| {
            let got = never_answers(n, wait);
            tx.send(wait.timed_out()).unwrap();
            got
        });
        assert!(rx.recv().unwrap(), "it reached its limit");
        assert!(!ports.is_open("a"));
        ports.open_all(&names(&["a"]), |_, _| Some(1u32));
        assert!(ports.is_open("a"));
    }

    #[test]
    fn a_port_that_answers_late_joins_the_open_ports_and_says_so() {
        let mut ports = Ports::new(AT_ONCE);
        let (told, hears) = mpsc::channel();
        ports.on_late(Arc::new(move || told.send(()).unwrap()));
        let (answer, waits) = mpsc::channel::<()>();
        let waits = Mutex::new(waits);
        ports.open_all(&names(&["a"]), move |_, _| {
            waits.lock().unwrap().recv().unwrap();
            Some(7u32)
        });
        assert!(!ports.is_open("a"));
        answer.send(()).unwrap();
        hears.recv_timeout(GUARD).expect("told that it opened");
        assert_eq!(ports.with_open(|open| open.map(|(k, c)| (k.clone(), *c)).collect::<Vec<_>>()), [("a".to_string(), 7)]);
    }

    #[test]
    fn a_port_whose_opening_panics_can_be_asked_for_again() {
        let mut ports = Ports::new(PATIENT);
        ports.open_all(&names(&["a"]), |_, _| -> Option<u32> { panic!("the backend failed") });
        assert!(!ports.is_open("a"));
        ports.open_all(&names(&["a"]), |_, _| Some(1u32));
        assert!(ports.is_open("a"));
    }

    #[test]
    fn a_port_closed_while_it_opens_stays_closed() {
        let mut ports = Ports::new(AT_ONCE);
        // Answers all the same, after the close: Windows may finish an
        // operation that was cancelled.
        ports.open_all(&names(&["a"]), |_, wait| {
            wait.wait();
            Some(1u32)
        });
        ports.close("a");
        for t in ports.finish() {
            t.join().unwrap();
        }
        assert!(!ports.is_open("a"));
    }
}
