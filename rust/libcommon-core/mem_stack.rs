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

//! [`TScope`], the Rust side of the C `t_scope`: a stack allocator on the `t_pool`.
//!
//! Unlike in C the [`TScope`] allocator object needs to be passed around to properly associate the
//! lifetimes of the variables.
//!
//! A scope exists only while a closure runs: [`TScope::scope`] pushes a frame, gives the closure
//! a reference to the scope, and pops the frame when the closure returns or unwinds. The caller
//! never owns a [`TScope`], so it cannot leak one. A leaked scope would never pop its frame. The
//! next pop of an outer scope would then release the values of the leaked scope, which safe code
//! could still use.
//!
//! The destructor is not called for values allocated by the [`TScope`].
//!
//! Using `thr::attach()` and `thr:detach()` are required to use [`TScope`].
//!
//! # Nested scopes
//!
//! The `t_pool` allocates on the innermost `t_scope` of the thread, so a [`TScope`] can only be
//! allocated on while it is itself the innermost one. Allocating on an outer [`TScope`] while a
//! nested `t_scope` is active would return a reference to memory that the nested scope releases:
//! it is undefined behavior, and debug builds panic instead; see [`TScope::assert_innermost`].
//!
//! ```no_run
//! use libcommon_core::mem_stack::TScope;
//!
//! TScope::scope(|outer| {
//!     TScope::scope(|_inner| {
//!         // Wrong: the inner scope releases the value before the end of `outer`. Debug builds
//!         // panic here.
//!         let value: &mut u32 = outer.t_new();
//!     });
//! });
//! ```

use std::mem::{self, MaybeUninit};
use std::ops::Drop;
use std::os::raw::c_void;
use std::slice::from_raw_parts_mut;

use crate::bindings::{
    MEM_RAW, mem_stack_pool_pop, mem_stack_pool_push, mp_imalloc, t_pool, t_stack_pool,
};

/// Rust representation of a `TScope`.
pub struct TScope {
    /// Frame of the `t_pool` stack that the scope allocates on.
    frame: *const c_void,

    /// Whether the scope pushed `frame` itself, and has to pop it when dropped.
    owns_frame: bool,
}

impl TScope {
    /// Run `f` in a new `t_scope`.
    ///
    /// The frame of the scope is popped when `f` returns or unwinds, so nothing that `f`
    /// allocates on the scope outlives the call. The build rejects a value of the scope that `f`
    /// returns:
    ///
    /// ```compile_fail
    /// use libcommon_core::mem_stack::TScope;
    ///
    /// let value: &mut u32 = TScope::scope(|t_scope| t_scope.t_new());
    /// ```
    pub fn scope<R, F: FnOnce(&TScope) -> R>(f: F) -> R {
        let t_scope = Self {
            frame: unsafe { mem_stack_pool_push(t_stack_pool()) },
            owns_frame: true,
        };

        f(&t_scope)
    }

    /// Run `f` in the `t_scope` of the caller, for example a C function that called Rust.
    ///
    /// `f` allocates on the innermost frame, which the caller pops after the call.
    pub fn parent<R, F: FnOnce(&TScope) -> R>(f: F) -> R {
        let t_scope = Self {
            frame: Self::current_frame(),
            owns_frame: false,
        };

        f(&t_scope)
    }

    /// Get the frame currently on top of the `t_pool` stack.
    fn current_frame() -> *const c_void {
        unsafe { (*t_stack_pool()).stack.cast::<c_void>() }
    }

    /// Check that `self` is the innermost `t_scope` currently active.
    ///
    /// The `t_pool` always allocates on the innermost frame of its stack, whereas the lifetime
    /// given to a value allocated on a [`TScope`] is the one of that [`TScope`]. Both have to
    /// designate the same frame: otherwise the value is released by the innermost `t_scope`,
    /// before the end of the [`TScope`], and every reference to it dangles.
    ///
    /// Every function that allocates on a [`TScope`] must call this method first. Those that
    /// allocate through [`Self::t_new`] or one of its variants get the check for free; those
    /// that call a C `t_*()` function have to call it explicitly.
    ///
    /// The check is only compiled in debug builds, like the `t_scope` checks of the C side: in
    /// release builds, allocating on a [`TScope`] that is not the innermost one is undefined
    /// behavior.
    ///
    /// # Panics
    ///
    /// In debug builds, `self` is not the innermost `t_scope` currently active.
    #[track_caller]
    pub fn assert_innermost(&self) {
        debug_assert!(
            self.frame == Self::current_frame(),
            "this TScope is not the innermost t_scope currently active: the allocation \
             would be released before the end of the TScope"
        );
    }

    /// Create a new value allocated on the `t_scope`.
    ///
    /// It is initialized to 0.
    ///
    /// # Panics
    ///
    /// In debug builds, `self` is not the innermost `t_scope` currently active.
    #[allow(clippy::mut_from_ref)]
    #[track_caller]
    pub fn t_new<T>(&self) -> &mut T {
        self.assert_innermost();

        unsafe {
            let p = mp_imalloc(t_pool(), mem::size_of::<T>(), mem::align_of::<T>(), 0);
            let p: *mut T = p.cast();
            &mut *p
        }
    }

    /// Create a new value allocated on the `t_scope`.
    ///
    /// It is uninitialized.
    ///
    /// # Panics
    ///
    /// In debug builds, `self` is not the innermost `t_scope` currently active.
    #[allow(clippy::mut_from_ref)]
    #[track_caller]
    pub fn t_new_uninit<T>(&self) -> &mut MaybeUninit<T> {
        self.assert_innermost();

        unsafe {
            let p = mp_imalloc(t_pool(), mem::size_of::<T>(), mem::align_of::<T>(), MEM_RAW);
            let p: *mut MaybeUninit<T> = p.cast();
            &mut *p
        }
    }

    /// Create a new slice allocated on the `t_scope`.
    ///
    /// It is initialized to 0.
    ///
    /// # Panics
    ///
    /// In debug builds, `self` is not the innermost `t_scope` currently active.
    #[allow(clippy::mut_from_ref)]
    #[track_caller]
    pub fn t_new_slice<T>(&self, len: usize) -> &mut [T] {
        self.assert_innermost();

        unsafe {
            let p = mp_imalloc(t_pool(), mem::size_of::<T>() * len, mem::align_of::<T>(), 0);
            let p: *mut T = p.cast();
            from_raw_parts_mut(p, len)
        }
    }

    /// Create a new slice allocated on the `t_scope`.
    ///
    /// It is uninitialized.
    ///
    /// # Panics
    ///
    /// In debug builds, `self` is not the innermost `t_scope` currently active.
    #[allow(clippy::mut_from_ref)]
    #[track_caller]
    pub fn t_new_slice_uninit<T>(&self, len: usize) -> &mut [MaybeUninit<T>] {
        self.assert_innermost();

        unsafe {
            let p = mp_imalloc(
                t_pool(),
                mem::size_of::<T>() * len,
                mem::align_of::<T>(),
                MEM_RAW,
            );
            let p: *mut MaybeUninit<T> = p.cast();
            from_raw_parts_mut(p, len)
        }
    }
}

/// Drop the `t_scope` if it was created.
impl Drop for TScope {
    fn drop(&mut self) {
        if self.owns_frame {
            let popped = unsafe { mem_stack_pool_pop(t_stack_pool()) };

            debug_assert!(popped == self.frame, "unbalanced t_scope");
        }
    }
}

/// Collect an iterator into a container allocated on the `t_pool` of a [`TScope`].
///
/// This is the `t_pool` counterpart of [`FromIterator`], which cannot receive the scope. It is
/// usually called through [`TCollect::t_collect`]; calling `t_from_iter` on the container type
/// works too.
pub trait TFromIterator<'a, A>: Sized {
    /// Build the container on the `t_pool` of `t_scope` from the items of `iter`.
    fn t_from_iter<I: IntoIterator<Item = A>>(t_scope: &'a TScope, iter: I) -> Self;
}

/// The `t_pool` counterpart of [`Iterator::collect`].
///
/// Every iterator gets this extension: `t_collect()` builds any [`TFromIterator`] container on
/// the `t_pool` of the given scope, the way `collect()` builds one allocated by libc.
///
/// # Example
///
/// ```ignore
/// TScope::scope(|t_scope| {
///     let vector: QVector<'_, u32> = (0..4).t_collect(t_scope);
/// });
/// ```
pub trait TCollect: Iterator + Sized {
    /// Collect the iterator into a container allocated on the `t_pool` of `t_scope`.
    #[track_caller]
    fn t_collect<'a, C>(self, t_scope: &'a TScope) -> C
    where
        C: TFromIterator<'a, Self::Item>,
    {
        C::t_from_iter(t_scope, self)
    }
}

impl<I: Iterator> TCollect for I {}

// {{{ Tests

#[cfg(test)]
#[allow(clippy::redundant_test_prefix)]
mod tests {
    use super::*;

    #[test]
    fn test_t_new() {
        TScope::scope(|t_scope| {
            let value: &mut u32 = t_scope.t_new();

            assert_eq!(*value, 0);
            *value = 1234;
            assert_eq!(*value, 1234);

            let slice: &mut [u32] = t_scope.t_new_slice(4);

            assert_eq!(slice, &[0, 0, 0, 0]);
        });
    }

    #[test]
    fn test_scope_returns_the_value_of_the_closure() {
        let len = TScope::scope(|t_scope| t_scope.t_new_slice::<u32>(4).len());

        assert_eq!(len, 4);
    }

    #[test]
    fn test_scope_pops_its_frame() {
        let before = TScope::current_frame();

        TScope::scope(|t_scope| {
            assert_ne!(t_scope.frame, before);
            assert_eq!(TScope::current_frame(), t_scope.frame);
        });
        assert_eq!(TScope::current_frame(), before);
    }

    #[test]
    fn test_t_new_on_the_innermost_scope() {
        TScope::scope(|outer| {
            let outer_value: &mut u32 = outer.t_new();

            *outer_value = 1;

            // Allocating on the innermost scope is always allowed.
            TScope::scope(|inner| {
                let inner_value: &mut u32 = inner.t_new();

                *inner_value = 2;
                assert_eq!(*inner_value, 2);
            });

            // And the outer scope is usable again once the inner one is popped.
            let other: &mut u32 = outer.t_new();

            *other = 3;
            assert_eq!((*outer_value, *other), (1, 3));
        });
    }

    #[test]
    fn test_parent_allocates_on_the_current_scope() {
        TScope::scope(|outer| {
            TScope::parent(|parent| {
                assert_eq!(parent.frame, outer.frame);

                let value: &mut u32 = parent.t_new();

                *value = 1234;
                assert_eq!(*value, 1234);
            });
            assert_eq!(TScope::current_frame(), outer.frame);
        });
    }

    /// Allocating on an outer scope while a nested one is active would return a reference to
    /// memory released by the nested scope, so it panics instead.
    #[test]
    #[cfg(debug_assertions)]
    #[should_panic(expected = "this TScope is not the innermost t_scope")]
    fn test_t_new_from_a_nested_scope_panics() {
        TScope::scope(|outer| {
            TScope::scope(|_inner| {
                let _value: &mut u32 = outer.t_new();
            });
        });
    }

    #[test]
    #[cfg(debug_assertions)]
    #[should_panic(expected = "this TScope is not the innermost t_scope")]
    fn test_t_new_slice_from_a_nested_scope_panics() {
        TScope::scope(|outer| {
            TScope::scope(|_inner| {
                let _slice: &mut [u32] = outer.t_new_slice(4);
            });
        });
    }

    #[test]
    #[cfg(debug_assertions)]
    #[should_panic(expected = "this TScope is not the innermost t_scope")]
    fn test_parent_then_nested_scope_panics() {
        TScope::parent(|parent| {
            TScope::scope(|_inner| {
                let _value: &mut u32 = parent.t_new();
            });
        });
    }
}

// }}}
