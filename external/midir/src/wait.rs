//! How long a `connect` waits for its port to open.

use std::sync::{Arc, Condvar, Mutex};
use std::time::Duration;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum State {
    Waiting,
    Completed,
    Cancelled,
    TimedOut,
}

/// The limit on one `connect`, which another thread can also cancel. WinRT
/// opens a port asynchronously and sets no limit of its own: a paired
/// Bluetooth device that is out of reach may never answer. The other backends
/// open a port in one call that nothing can interrupt, and do not use this.
///
/// Clones share one wait. Make a new one for each `connect`.
#[derive(Clone, Debug)]
pub struct ConnectWait {
    shared: Arc<(Mutex<State>, Condvar)>,
    limit: Duration,
}

impl ConnectWait {
    /// A wait of at most `limit`.
    pub fn new(limit: Duration) -> Self {
        ConnectWait {
            shared: Arc::new((Mutex::new(State::Waiting), Condvar::new())),
            limit,
        }
    }

    /// End the wait now: the `connect` fails. Nothing changes if it has ended.
    pub fn cancel(&self) {
        self.end(State::Cancelled);
    }

    /// The port has answered. For the backend that waits.
    pub fn complete(&self) {
        self.end(State::Completed);
    }

    /// Block until the port answers (true), or the wait is cancelled or
    /// reaches its limit (false). For the backend that waits.
    pub fn wait(&self) -> bool {
        let (state, changed) = &*self.shared;
        let (mut state, _) = changed
            .wait_timeout_while(state.lock().unwrap(), self.limit, |s| *s == State::Waiting)
            .unwrap();
        if *state == State::Waiting {
            *state = State::TimedOut;
        }
        *state == State::Completed
    }

    /// Whether the wait ended by reaching its limit.
    pub fn timed_out(&self) -> bool {
        *self.shared.0.lock().unwrap() == State::TimedOut
    }

    fn end(&self, how: State) {
        let (state, changed) = &*self.shared;
        let mut state = state.lock().unwrap();
        if *state == State::Waiting {
            *state = how;
            changed.notify_all();
        }
    }
}
