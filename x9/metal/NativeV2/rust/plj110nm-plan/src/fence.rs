// SPDX-License-Identifier: MIT
//! Fence timelines and Metal event bookkeeping.
//!
//! The kernel executes submissions of one connection in a global FIFO, so a GPU-side wait on a
//! value that an *earlier* submission signals is already satisfied by ordering. A wait on a value
//! nobody has submitted yet (MTLEvent wait encoded before the matching signal is committed, or a
//! shared event signalled from the CPU later) must hold the batch on the host until the value is
//! scheduled; that is what [`EventTable::scheduled_at_least`] answers. Completion is separate:
//! [`EventTable::complete_through`] publishes the values whose signalling submission retired.

use plj110nm_schema::*;

/// CPU wait bound: default 30 s; `NATIVE_METAL_FENCE_WAIT_TIMEOUT_MS` clamps to [1 s, 120 s].
pub fn wait_timeout_ms(env_value: Option<&str>) -> u64 {
    match env_value.and_then(|v| v.trim().parse::<u64>().ok()) {
        Some(ms) => ms.clamp(PLJ110NM_FENCE_WAIT_MIN_MS, PLJ110NM_FENCE_WAIT_MAX_MS),
        None => PLJ110NM_FENCE_WAIT_DEFAULT_MS,
    }
}

/// One device-wide submission timeline (the kernel's per-connection submission ids).
#[derive(Debug)]
pub struct Timeline {
    pub backend_kind: u32,
    pub generation: u64,
    submitted: u64,
    completed: u64,
    failed: Option<u64>,
}

impl Timeline {
    pub fn new(backend_kind: u32, generation: u64) -> Self {
        Self { backend_kind, generation, submitted: 0, completed: 0, failed: None }
    }
    pub fn next_value(&self) -> u64 {
        self.submitted + 1
    }
    pub fn mark_submitted(&mut self, value: u64) {
        debug_assert_eq!(value, self.submitted + 1);
        self.submitted = value;
    }
    pub fn mark_completed(&mut self, value: u64) {
        if value > self.completed && value <= self.submitted {
            self.completed = value;
        }
    }
    pub fn mark_failed(&mut self, value: u64) {
        self.failed = Some(self.failed.map_or(value, |f| f.min(value)));
    }
    pub fn submitted(&self) -> u64 {
        self.submitted
    }
    pub fn completed(&self) -> u64 {
        self.completed
    }
    pub fn token(&self, queue_id: u32, value: u64) -> PLJ110NmFenceToken {
        PLJ110NmFenceToken { backend_kind: self.backend_kind, queue_id, generation: self.generation, value }
    }
    pub fn status(&self, t: &PLJ110NmFenceToken) -> u32 {
        if t.backend_kind != self.backend_kind || t.generation != self.generation {
            return plj110nm_fence_status::LOST;
        }
        if t.value == 0 || t.value > self.submitted {
            return plj110nm_fence_status::ERROR;
        }
        if self.failed.is_some_and(|f| t.value >= f) {
            return plj110nm_fence_status::ERROR;
        }
        if t.value <= self.completed { plj110nm_fence_status::COMPLETE } else { plj110nm_fence_status::PENDING }
    }
}

#[derive(Clone, Copy, Debug, Default)]
struct Event {
    live: bool,
    shared: bool,
    /// Highest value a committed submission (or the CPU) will signal.
    scheduled: u64,
    /// Highest value actually reached (CPU signal or retired GPU signal).
    completed: u64,
}

/// Pending GPU signals: (submission value, event id, event value).
#[derive(Default)]
pub struct EventTable {
    events: Vec<Event>,
    pending: Vec<(u64, u32, u64)>,
}

impl EventTable {
    pub fn create(&mut self, shared: bool) -> u32 {
        let e = Event { live: true, shared, ..Default::default() };
        if let Some(i) = self.events.iter().position(|e| !e.live) {
            self.events[i] = e;
            return i as u32 + 1;
        }
        self.events.push(e);
        self.events.len() as u32
    }
    pub fn destroy(&mut self, id: u32) {
        if let Some(e) = self.get_mut(id) {
            *e = Event::default();
        }
        self.pending.retain(|p| p.1 != id);
    }
    fn get_mut(&mut self, id: u32) -> Option<&mut Event> {
        self.events.get_mut((id as usize).checked_sub(1)?).filter(|e| e.live)
    }
    fn get(&self, id: u32) -> Option<&Event> {
        self.events.get((id as usize).checked_sub(1)?).filter(|e| e.live)
    }
    pub fn is_shared(&self, id: u32) -> Option<bool> {
        self.get(id).map(|e| e.shared)
    }
    /// CPU signal (MTLSharedEvent.signaledValue = v). Values only move forward.
    pub fn cpu_signal(&mut self, id: u32, value: u64) -> bool {
        match self.get_mut(id) {
            Some(e) => {
                e.scheduled = e.scheduled.max(value);
                e.completed = e.completed.max(value);
                true
            }
            None => false,
        }
    }
    /// A committed submission will signal (id, value) when it retires.
    pub fn schedule_signal(&mut self, submission: u64, id: u32, value: u64) -> bool {
        match self.get_mut(id) {
            Some(e) => {
                e.scheduled = e.scheduled.max(value);
                self.pending.push((submission, id, value));
                true
            }
            None => false,
        }
    }
    pub fn scheduled_at_least(&self, id: u32, value: u64) -> Option<bool> {
        self.get(id).map(|e| e.scheduled >= value)
    }
    pub fn completed_value(&self, id: u32) -> Option<u64> {
        self.get(id).map(|e| e.completed)
    }
    /// Publishes every signal whose submission value <= `submission`. Returns how many fired.
    pub fn complete_through(&mut self, submission: u64) -> usize {
        let mut fired = Vec::new();
        self.pending.retain(|&(s, id, v)| {
            if s <= submission {
                fired.push((id, v));
                false
            } else {
                true
            }
        });
        for &(id, v) in &fired {
            if let Some(e) = self.get_mut(id) {
                e.completed = e.completed.max(v);
            }
        }
        fired.len()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn timeout_policy() {
        assert_eq!(wait_timeout_ms(None), 30_000);
        assert_eq!(wait_timeout_ms(Some("5")), 1_000);
        assert_eq!(wait_timeout_ms(Some("999999")), 120_000);
        assert_eq!(wait_timeout_ms(Some("45000")), 45_000);
        assert_eq!(wait_timeout_ms(Some("garbage")), 30_000);
    }

    #[test]
    fn timeline_status_and_generation() {
        let mut t = Timeline::new(plj110nm_backend_kind::KERNEL_V1, 3);
        let v = t.next_value();
        t.mark_submitted(v);
        let tok = t.token(1, v);
        assert_eq!(t.status(&tok), plj110nm_fence_status::PENDING);
        t.mark_completed(v);
        assert_eq!(t.status(&tok), plj110nm_fence_status::COMPLETE);
        let stale = PLJ110NmFenceToken { generation: 2, ..tok };
        assert_eq!(t.status(&stale), plj110nm_fence_status::LOST);
        let future = PLJ110NmFenceToken { value: 9, ..tok };
        assert_eq!(t.status(&future), plj110nm_fence_status::ERROR);
    }

    #[test]
    fn events_wait_before_signal_and_cpu_signal() {
        let mut e = EventTable::default();
        let id = e.create(false);
        assert_eq!(e.scheduled_at_least(id, 1), Some(false), "wait before any signal must hold the batch");
        e.schedule_signal(5, id, 1);
        assert_eq!(e.scheduled_at_least(id, 1), Some(true));
        assert_eq!(e.completed_value(id), Some(0));
        assert_eq!(e.complete_through(4), 0);
        assert_eq!(e.complete_through(5), 1);
        assert_eq!(e.completed_value(id), Some(1));
        let s = e.create(true);
        e.cpu_signal(s, 7);
        e.cpu_signal(s, 3);
        assert_eq!(e.completed_value(s), Some(7), "values never move backwards");
        e.destroy(id);
        assert_eq!(e.completed_value(id), None);
        assert_eq!(e.create(false), id, "slot reused");
    }
}
