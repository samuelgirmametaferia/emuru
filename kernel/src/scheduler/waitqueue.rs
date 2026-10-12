// src/scheduler/waitqueue.rs

use crate::objects::{EmuruHandle, TaskState, TypedHandle};

/// An O(1) wait queue backed by the thread slab, avoiding dynamic heap allocation.
pub struct WaitQueue {
    pub head: Option<EmuruHandle>,
    pub tail: Option<EmuruHandle>,
}

impl WaitQueue {
    /// Creates a new empty WaitQueue.
    pub const fn new() -> Self {
        Self {
            head: None,
            tail: None,
        }
    }

    /// Checks if the wait queue is empty.
    #[inline(always)]
    pub fn is_empty(&self) -> bool {
        self.head.is_none()
    }

    /// Returns the handle of the head task without dequeuing it.
    #[inline(always)]
    pub fn peek(&self) -> Option<EmuruHandle> {
        self.head
    }

    /// Inserts a task at the tail of the wait queue in O(1) time and marks it as Blocked.
    ///
    /// # Safety
    /// Caller must guarantee concurrency is managed and THREAD_SLAB is valid.
    pub unsafe fn enqueue(&mut self, task_h: EmuruHandle) {
        let mut slab_guard = crate::scheduler::THREAD_SLAB.lock();
        let thread_slab = match slab_guard.as_mut() {
            Some(s) => s,
            None => return,
        };

        let task = match thread_slab.get_mut(TypedHandle::from_raw_handle(task_h)) {
            Some(t) => t,
            None => return,
        };

        // Guard: Do not re-enqueue if task is already linked or is already head
        if self.head == Some(task_h) || task.wait_prev.is_some() || task.wait_next.is_some() {
            return;
        }

        task.state = TaskState::Blocked;
        task.wait_prev = self.tail;
        task.wait_next = None;

        let h = Some(task_h);
        if let Some(tail_h) = self.tail {
            if let Some(tail_task) = thread_slab.get_mut(TypedHandle::from_raw_handle(tail_h)) {
                tail_task.wait_next = h;
            }
        } else {
            self.head = h;
        }
        self.tail = h;
    }

    /// Removes and returns the head task from the wait queue in O(1) time and marks it as Ready.
    ///
    /// # Safety
    /// Caller must guarantee concurrency is managed and THREAD_SLAB is valid.
    pub unsafe fn dequeue(&mut self) -> Option<EmuruHandle> {
        let head_h = self.head?;
        let mut slab_guard = crate::scheduler::THREAD_SLAB.lock();
        let thread_slab = slab_guard.as_mut()?;

        // Extract next pointer immutably in a separate scope to release the borrow
        let next_h = {
            let task = thread_slab.get(TypedHandle::from_raw_handle(head_h))?;
            task.wait_next
        };

        // Update queue head
        self.head = next_h;

        if let Some(next_h) = next_h {
            if let Some(next_task) = thread_slab.get_mut(TypedHandle::from_raw_handle(next_h)) {
                next_task.wait_prev = None;
            }
        } else {
            self.tail = None;
        }

        // Clear node links and set state to Ready
        if let Some(task) = thread_slab.get_mut(TypedHandle::from_raw_handle(head_h)) {
            task.wait_prev = None;
            task.wait_next = None;
            task.state = TaskState::Ready;
        }

        Some(head_h)
    }

    /// Unlinks a specific task from anywhere in the wait queue in O(1) time.
    ///
    /// # Safety
    /// Caller must guarantee concurrency is managed and THREAD_SLAB is valid.
    pub unsafe fn remove(&mut self, task_h: EmuruHandle) {
        let mut slab_guard = crate::scheduler::THREAD_SLAB.lock();
        let thread_slab = match slab_guard.as_mut() {
            Some(s) => s,
            None => return,
        };

        // Read prev and next pointers
        let (prev_h, next_h) = match thread_slab.get(TypedHandle::from_raw_handle(task_h)) {
            Some(task) => (task.wait_prev, task.wait_next),
            None => return,
        };

        // Critical Guard: Verify task_h actually belongs to THIS wait queue.
        if self.head != Some(task_h) && prev_h.is_none() {
            return;
        }

        // Link prev node to next node
        if let Some(p_h) = prev_h {
            if let Some(p_task) = thread_slab.get_mut(TypedHandle::from_raw_handle(p_h)) {
                p_task.wait_next = next_h;
            }
        } else {
            self.head = next_h;
        }

        // Link next node to prev node
        if let Some(n_h) = next_h {
            if let Some(n_task) = thread_slab.get_mut(TypedHandle::from_raw_handle(n_h)) {
                n_task.wait_prev = prev_h;
            }
        } else {
            self.tail = prev_h;
        }

        // Clear links on the unlinked task and transition state to Ready
        if let Some(task) = thread_slab.get_mut(TypedHandle::from_raw_handle(task_h)) {
            task.wait_prev = None;
            task.wait_next = None;
            task.state = TaskState::Ready;
        }
    }
}
