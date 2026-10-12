// src/scheduler/run_queue.rs

use crate::objects::{ChunkedObjectArena, Task};
use crate::objects::{EmuruHandle, TaskState, TypedHandle};

pub trait TaskStore {
    fn task(&self, handle: EmuruHandle) -> Option<&Task>;
    fn task_mut(&mut self, handle: EmuruHandle) -> Option<&mut Task>;
}

impl TaskStore for ChunkedObjectArena<Task> {
    #[inline(always)]
    fn task(&self, handle: EmuruHandle) -> Option<&Task> {
        self.get(TypedHandle::from_raw_handle(handle))
    }

    #[inline(always)]
    fn task_mut(&mut self, handle: EmuruHandle) -> Option<&mut Task> {
        self.get_mut(TypedHandle::from_raw_handle(handle))
    }
}

impl TaskStore for super::task_table::HotTaskGuard<'_> {
    #[inline(always)]
    fn task(&self, handle: EmuruHandle) -> Option<&Task> {
        self.get(handle)
    }

    #[inline(always)]
    fn task_mut(&mut self, handle: EmuruHandle) -> Option<&mut Task> {
        self.get_mut(handle)
    }
}

#[derive(Clone, Copy)]
pub struct PriorityQueue {
    pub head: Option<EmuruHandle>,
    pub tail: Option<EmuruHandle>,
}

impl PriorityQueue {
    pub const fn new() -> Self {
        Self {
            head: None,
            tail: None,
        }
    }
}

pub struct RunQueue {
    pub queues: [PriorityQueue; 256],
    pub bitmap: [u64; 4],
    runnable_count: usize,
}

impl RunQueue {
    pub const fn new() -> Self {
        Self {
            queues: [PriorityQueue::new(); 256],
            bitmap: [0; 4],
            runnable_count: 0,
        }
    }

    /// Enqueues a task handle into the O(1) priority runqueue using an explicit slab reference.
    pub fn enqueue(&mut self, thread_h: EmuruHandle, thread_slab: &mut impl TaskStore) {
        // 1. Mutate the incoming task, reset its links, and extract its priority and current queue tail
        let (prio, old_tail) = {
            let task = match thread_slab.task_mut(thread_h) {
                Some(t) => t,
                None => return,
            };
            if task.on_run_queue {
                return;
            }
            let prio = task.priority as usize;
            task.state = TaskState::Ready;
            task.on_run_queue = true;
            task.run_prev = None;
            task.run_next = None;
            (prio, self.queues[prio].tail)
        };

        let queue = &mut self.queues[prio];

        if let Some(old_tail_handle) = old_tail {
            // Update the new task's prev pointer
            if let Some(task) = thread_slab.task_mut(thread_h) {
                task.run_prev = Some(old_tail_handle);
            }

            // Update the old tail task's next pointer
            if let Some(old_tail_task) = thread_slab.task_mut(old_tail_handle) {
                old_tail_task.run_next = Some(thread_h);
            }

            queue.tail = Some(thread_h);
        } else {
            queue.head = Some(thread_h);
            queue.tail = Some(thread_h);
        }

        self.bitmap[prio / 64] |= 1 << (prio % 64);
        self.runnable_count += 1;
    }
    /// Dequeues a task handle from the O(1) priority runqueue.
    pub unsafe fn dequeue(&mut self, thread_h: EmuruHandle, thread_slab: &mut impl TaskStore) {
        let (prio, prev, next) = {
            let task = match thread_slab.task_mut(thread_h) {
                Some(t) => t,
                None => return,
            };
            if !task.on_run_queue {
                return;
            }
            (task.priority as usize, task.run_prev, task.run_next)
        };

        // Update previous task's next pointer
        if let Some(prev_h) = prev {
            if let Some(prev_task) = thread_slab.task_mut(prev_h) {
                prev_task.run_next = next;
            }
        } else {
            self.queues[prio].head = next;
        }

        // Update next task's prev pointer
        if let Some(next_h) = next {
            if let Some(next_task) = thread_slab.task_mut(next_h) {
                next_task.run_prev = prev;
            }
        } else {
            self.queues[prio].tail = prev;
        }

        // Clear target task links
        if let Some(task) = thread_slab.task_mut(thread_h) {
            task.run_prev = None;
            task.run_next = None;
            task.on_run_queue = false;
        }

        if self.queues[prio].head.is_none() {
            self.bitmap[prio / 64] &= !(1 << (prio % 64));
        }
        self.runnable_count = self.runnable_count.saturating_sub(1);
    }
    /// Finds the highest priority with a non-empty queue using bitmap scanning.
    pub fn find_highest_priority(&self) -> Option<u8> {
        for (idx, &word) in self.bitmap.iter().enumerate() {
            if word != 0 {
                let bit = word.trailing_zeros() as usize;
                let prio = (idx * 64) + bit;
                if prio < 256 {
                    return Some(prio as u8);
                }
            }
        }
        None
    }

    /// Check if the run queue is empty.
    pub fn is_empty(&self) -> bool {
        self.find_highest_priority().is_none()
    }

    /// Return the total number of runnable task handles across all priority levels.
    pub fn len(&self) -> usize {
        self.runnable_count
    }
}
