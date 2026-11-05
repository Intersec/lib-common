/***************************************************************************/
/*                                                                         */
/* Copyright 2026 INTERSEC SA                                              */
/*                                                                         */
/* Licensed under the Apache License, Version 2.0 (the "License");         */
/* you may not use this file except in compliance with the License.        */
/* You may obtain a copy of the License at                                 */
/*                                                                         */
/*     http://www.apache.org/licenses/LICENSE-2.0                          */
/*                                                                         */
/* Unless required by applicable law or agreed to in writing, software     */
/* distributed under the License is distributed on an "AS IS" BASIS,       */
/* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.*/
/* See the License for the specific language governing permissions and     */
/* limitations under the License.                                          */
/*                                                                         */
/***************************************************************************/

//! Attach Rust threads to lib-common, and run closures as lib-common thread jobs.
//!
//! A thread that the C code did not create must call [`attach()`] before it uses a
//! [`TScope`](crate::mem_stack::TScope), and [`detach()`] before it ends.
//!
//! Most of the C code runs only on the main thread. [`main_c_queue_schedule()`] runs a closure
//! there. A [`Syn`] runs closures in the thread pool of lib-common or in the main thread, and
//! waits for them.

use std::ptr::NonNull;

use crate::bindings::{
    thr_attach, thr_detach, thr_id, thr_is_initialized, thr_is_on_queue, thr_job_t, thr_queue,
    thr_queue_main_g, thr_syn_delete, thr_syn_new, thr_syn_queue, thr_syn_schedule, thr_syn_t,
    thr_syn_wait,
};

// {{{ Attach/Detach

/// Attach the thread to `libcommon` and call the attach callbacks.
pub fn attach() {
    unsafe {
        thr_attach();
    };
}

/// Detach the thread from `libcommon` and call the detach callbacks.
pub fn detach() {
    unsafe {
        thr_detach();
    };
}

// }}}
// {{{ Closure jobs

/// A lib-common thread job that runs a closure once.
#[repr(C)]
struct ClosureJob<F>
where
    F: FnOnce(*mut thr_syn_t) + Send + 'static,
{
    // Should always be put at the beginning to allow proper casting.
    job: thr_job_t,
    callback: F,
}

/// Trampoline function to call the closure of a job, then free the job.
unsafe extern "C" fn closure_job_run<F>(job: *mut thr_job_t, syn: *mut thr_syn_t)
where
    F: FnOnce(*mut thr_syn_t) + Send + 'static,
{
    let job_ptr = job.cast::<ClosureJob<F>>();
    let job = unsafe { Box::from_raw(job_ptr) };
    (job.callback)(syn);
}

/// Make a job that runs `callback` with the `thr_syn_t` of the job, NULL if it has none.
fn closure_job_new<F>(callback: F) -> *mut thr_job_t
where
    F: FnOnce(*mut thr_syn_t) + Send + 'static,
{
    let job = ClosureJob {
        job: thr_job_t {
            // Bindgen is weird and expects an Option here.
            run: Some(closure_job_run::<F>),
        },
        callback,
    };

    Box::into_raw(Box::new(job)).cast()
}

// }}}
// {{{ Run main thread

/// Whether the current thread is the main C thread.
#[inline]
pub fn is_main_c_thread() -> bool {
    unsafe { thr_is_on_queue(thr_queue_main_g) }
}

/// Schedule a closure to be run on the main C thread.
///
/// # Example
///
/// ```ignore
/// main_c_queue_schedule(move || {
///     unsafe {
///         ic_reply(...);
///     }
/// });
/// ```
pub fn main_c_queue_schedule<F>(callback: F)
where
    F: FnOnce() + Send + 'static,
{
    // Assert that the `thr` module is initialized.
    debug_assert!(unsafe { thr_is_initialized() });

    if is_main_c_thread() {
        // We are already on the main C thread, run the callback immediately.
        callback();
        return;
    }

    // Else, schedule the callback on the main thread.
    unsafe {
        thr_queue(thr_queue_main_g, closure_job_new(move |_syn| callback()));
    }
}

// }}}
// {{{ Syn

/// Whether the `thr` module is loaded, and the thread is the main thread or a thread of the
/// lib-common pool.
fn thread_can_use_syn() -> bool {
    // The main thread has a `thr_id()` before the `thr` module loads, so the module needs its own
    // check.
    unsafe { thr_is_initialized() && thr_id() != usize::MAX }
}

/// A set of jobs that a thread can wait for: a lib-common `thr_syn_t`.
///
/// A job of the set runs in the thread pool of lib-common, or in the main thread queue. It can
/// add other jobs to the set, through the [`SynJob`] that it gets. [`Syn::wait()`] returns
/// when every job of the set ended.
///
/// A `Syn` works only in the main thread and in the threads of the lib-common pool:
/// `thr_syn_schedule()` and `thr_syn_wait()` need the job queue of the thread, and [`attach()`]
/// gives none. The `thr` module must be loaded when the set is created, and while the set has
/// jobs.
///
/// In a job of the main queue, a wait cannot run the main queue: if the set has a job in the
/// main queue, [`Syn::wait()`] and the drop never return. See `thr_main_queue_is_draining()`.
pub struct Syn {
    job: SynJob,
}

impl Syn {
    /// Create an empty set of jobs.
    ///
    /// # Panics
    ///
    /// If the `thr` module is not loaded, or if the thread is neither the main thread nor a thread
    /// of the lib-common pool.
    pub fn new() -> Self {
        // `Syn` is not `Send`: the check of the thread covers every use of the set.
        assert!(
            thread_can_use_syn(),
            "a Syn needs the thr module, and the main thread or a thread of the lib-common pool"
        );
        Self {
            job: SynJob {
                syn: NonNull::new(unsafe { thr_syn_new() })
                    .expect("thr_syn_new() never returns NULL"),
            },
        }
    }

    /// Run `job` in the thread pool, as a job of the set.
    pub fn schedule<F>(&self, job: F)
    where
        F: FnOnce(&SynJob) + Send + 'static,
    {
        self.job.schedule(job);
    }

    /// Run `job` in the main thread queue, as a job of the set.
    pub fn queue_main<F>(&self, job: F)
    where
        F: FnOnce(&SynJob) + Send + 'static,
    {
        self.job.queue_main(job);
    }

    /// Wait for the end of every job of the set, the jobs that the jobs add included.
    ///
    /// In the main thread, it runs the jobs of the main queue while it waits, except in a job of
    /// the main queue: see [`Syn`].
    pub fn wait(&self) {
        unsafe {
            thr_syn_wait(self.job.syn.as_ptr());
        }
    }
}

impl Default for Syn {
    fn default() -> Self {
        Self::new()
    }
}

impl Drop for Syn {
    /// Wait for the jobs of the set, then free the `thr_syn_t`.
    ///
    /// `thr_syn_delete()` alone does not run the jobs of the main queue: a drop in the main
    /// thread would then wait for them forever.
    fn drop(&mut self) {
        let mut syn = self.job.syn.as_ptr();

        self.wait();
        unsafe {
            thr_syn_delete(&raw mut syn);
        }
    }
}

/// The set of a running job, to add other jobs to it.
pub struct SynJob {
    syn: NonNull<thr_syn_t>,
}

impl SynJob {
    /// Run `job` in the thread pool, as a job of the same set.
    pub fn schedule<F>(&self, job: F)
    where
        F: FnOnce(&SynJob) + Send + 'static,
    {
        unsafe {
            thr_syn_schedule(self.syn.as_ptr(), syn_job_new(job));
        }
    }

    /// Run `job` in the main thread queue, as a job of the same set.
    pub fn queue_main<F>(&self, job: F)
    where
        F: FnOnce(&SynJob) + Send + 'static,
    {
        unsafe {
            thr_syn_queue(self.syn.as_ptr(), thr_queue_main_g, syn_job_new(job));
        }
    }
}

/// Make a job that runs `job` with the [`SynJob`] of its set.
fn syn_job_new<F>(job: F) -> *mut thr_job_t
where
    F: FnOnce(&SynJob) + Send + 'static,
{
    closure_job_new(move |syn| {
        let syn = NonNull::new(syn).expect("a job of a thr_syn_t gets its thr_syn_t");

        job(&SynJob { syn });
    })
}

// }}}
// {{{ Tests

#[cfg(test)]
mod test {
    use std::sync::atomic::{AtomicU32, Ordering};
    use std::thread;

    use super::{Syn, attach, detach, main_c_queue_schedule, thread_can_use_syn};
    use crate::bindings::{
        el_blocker_register, el_loop, el_unregister, ev_t, module_release, module_require,
        thr_assert_is_main_thread, thr_get_module, thr_is_on_queue, thr_queue_main_g,
    };
    use crate::test_sync::c_event_loop_guard;

    static RESULT: AtomicU32 = AtomicU32::new(0);

    struct ElBlocker(*mut ev_t);
    unsafe impl Send for ElBlocker {}

    #[test]
    fn main_c_queue_schedule_from_other_thread() {
        let _guard = c_event_loop_guard();

        unsafe {
            module_require(thr_get_module());
        }

        let blocker = ElBlocker(unsafe { el_blocker_register() });

        let handle = thread::spawn(move || {
            attach();
            main_c_queue_schedule(move || {
                // Force capture of the whole `blocker` (which is `Send`) instead of
                // disjointly capturing `blocker.0` (which is not `Send`).
                let mut blocker = blocker;

                unsafe {
                    thr_assert_is_main_thread();
                }

                RESULT.store(42, Ordering::SeqCst);

                unsafe {
                    el_unregister(&raw mut blocker.0);
                }
            });
            detach();
        });

        unsafe {
            el_loop();
        }

        handle.join().expect("rust thread panicked");

        assert_eq!(RESULT.load(Ordering::SeqCst), 42);

        unsafe {
            module_release(thr_get_module());
        }
    }

    #[test]
    fn thr_syn_waits_for_the_jobs_that_jobs_add() {
        static IN_POOL: AtomicU32 = AtomicU32::new(0);
        static IN_MAIN: AtomicU32 = AtomicU32::new(0);
        let _guard = c_event_loop_guard();

        unsafe {
            module_require(thr_get_module());
        }

        let syn = Syn::new();

        // Each job of the pool adds a job of the main queue, which the wait runs.
        for _ in 0..4 {
            syn.schedule(|job| {
                IN_POOL.fetch_add(1, Ordering::SeqCst);
                job.queue_main(|_| {
                    assert!(unsafe { thr_is_on_queue(thr_queue_main_g) });
                    IN_MAIN.fetch_add(1, Ordering::SeqCst);
                });
            });
        }
        syn.queue_main(|_| {
            IN_MAIN.fetch_add(1, Ordering::SeqCst);
        });
        syn.wait();

        assert_eq!(IN_POOL.load(Ordering::SeqCst), 4);
        assert_eq!(IN_MAIN.load(Ordering::SeqCst), 5);

        drop(syn);
        unsafe {
            module_release(thr_get_module());
        }
    }

    #[test]
    fn thr_syn_drop_runs_the_jobs_of_the_main_queue() {
        static IN_MAIN: AtomicU32 = AtomicU32::new(0);
        let _guard = c_event_loop_guard();

        unsafe {
            module_require(thr_get_module());
        }

        let syn = Syn::new();

        // The test calls no wait(): the drop must run the job of the main queue itself, as
        // thr_syn_delete() alone does not.
        syn.schedule(|job| {
            job.queue_main(|_| {
                IN_MAIN.fetch_add(1, Ordering::SeqCst);
            });
        });
        drop(syn);

        assert_eq!(IN_MAIN.load(Ordering::SeqCst), 1);

        unsafe {
            module_release(thr_get_module());
        }
    }

    #[test]
    #[should_panic(expected = "a Syn needs the thr module, and the main thread")]
    fn thr_syn_needs_the_thr_module() {
        let _guard = c_event_loop_guard();
        let _syn = Syn::new();
    }

    #[test]
    fn thr_syn_refuses_an_attached_thread() {
        let _guard = c_event_loop_guard();

        unsafe {
            module_require(thr_get_module());
        }
        assert!(thread_can_use_syn());

        // The thread checks the condition of `Syn::new()` and does not panic: with
        // `panic = "abort"`, the panic hook would exit from the thread, where `thr_shutdown()`
        // crashes.
        let in_attached_thread = thread::spawn(|| {
            attach();
            let res = thread_can_use_syn();
            detach();
            res
        })
        .join()
        .expect("the attached thread does not panic");
        assert!(!in_attached_thread);

        unsafe {
            module_release(thr_get_module());
        }
    }
}

// }}}
