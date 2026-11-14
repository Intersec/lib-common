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

//! [`QVector`], the Rust wrapper around a C `qv_t` vector.
//!
//! [`QVector`] wraps a C `qvector_t` and behaves like a [`Vec`]. It derefs to a slice, so the
//! whole slice API (indexing, iteration, sorting, searching) is available on it.
//!
//! One method differs from [`Vec`]: [`QVector::splice`] takes a slice and returns the inserted
//! elements, where [`Vec::splice`] takes an iterator and returns the removed ones.
//!
//! # Allocator
//!
//! The constructor chooses the allocator. Rust code cannot change it afterwards, and the C code
//! that gets [`QVector::as_mut_c_ptr`] must keep it:
//!
//! - [`QVector::new`] allocates with libc.
//! - [`QVector::t_new`] allocates on the `t_pool` of a [`TScope`]. The vector borrows the
//!   [`TScope`], so it cannot outlive it.
//! - [`QVector::from_stack_buffer`] starts on a caller-provided buffer, and falls back to libc if
//!   it has to grow.
//!
//! A `QVector<'static, T>` is on no `t_pool`, so it can move to another thread: it is `Send` when
//! its elements are. A vector on a `t_pool` cannot move to another thread:
//!
//! ```compile_fail
//! use libcommon_core::mem_stack::TScope;
//! use libcommon_core::qvector::QVector;
//!
//! fn send<T: Send>(_: T) {}
//!
//! TScope::scope(|t_scope| {
//!     send(QVector::<u32>::t_new(t_scope));
//! });
//! ```
//!
//! # Element ownership
//!
//! A [`QVector`] owns its elements: they are dropped when the vector is dropped. This is the
//! equivalent of the C `qv_deep_wipe()`. Use an owning element type to get it:
//!
//! - `QVector<lstr_t>` only frees its buffer, like the C `qv_wipe()`. Use it for vectors of
//!   borrowed values, which is what most C functions fill.
//! - `QVector<OwnedUtf8Lstr>` also calls `lstr_wipe()` on every element, like the C
//!   `qv_deep_wipe()`.
//!
//! Both have the same layout, so both can be passed to C.
//!
//! # Interfacing with C
//!
//! Every generated `qv_t` type implements [`QVectorType`]. No conversion ever copies the elements:
//! a `qv_t` and a [`QVector`] have the same layout, so only the descriptor moves.
//!
//! A C prototype takes a `qv_t` by pointer, so that is what the conversions take too. The element
//! type comes from the pointer, so it never has to be named:
//!
//! - [`QVector::from_c_ptr`] and [`QVector::from_c_ptr_mut`] borrow a vector that C owns, through
//!   a pointer. [`QVector::from_c_ptr_opt`] and [`QVector::from_c_ptr_mut_opt`] accept a null one.
//! - [`QVector::borrow_c`] and [`QVector::borrow_c_mut`] do the same from a reference.
//! - [`QVector::as_c_ptr`] and [`QVector::as_mut_c_ptr`] pass a vector to a C function.
//!   [`QVector::as_c_ptr`] also passes a vector of owned values, such as
//!   `QVector<OwnedUtf8Lstr>` for a `qv_t(lstr)`, if their type has the layout of the C element
//!   type: see [`CRepr`].
//! - [`QVector::take_from_c_ptr`] and [`QVector::move_into_c_ptr`] transfer the ownership of the
//!   buffer through a pointer.
//! - [`QVector::from_c`] and [`QVector::into_c`] do the same by value, for a `qv_t` held by value.
//!
//! A Rust `Vec` reaches C without a copy too: [`QVector::from_vec`] takes its buffer, and
//! [`QVector::into_vec`] gives a buffer of the libc pool back to a `Vec`. [`QVector::view`] gives
//! C a read-only vector of the elements of any slice.

use std::fmt;
use std::iter::FusedIterator;
use std::marker::PhantomData;
use std::mem::{ManuallyDrop, MaybeUninit};
use std::ops::{Bound, Deref, DerefMut, RangeBounds};
use std::os::raw::{c_int, c_void};
use std::ptr;
use std::ptr::NonNull;
use std::slice;

use crate::bindings::{
    __qvector_grow, mem_pool_libc, mem_pool_static, mem_pool_t, qvector_growlen, qvector_optimize,
    qvector_reset, qvector_splice, qvector_t, qvector_wipe, t_pool,
};
use crate::helpers::{CRepr, slice_from_nullable_raw_parts, slice_from_nullable_raw_parts_mut};
use crate::mem_stack::{TCollect as _, TFromIterator, TScope};

// {{{ QVectorType

/// Trait implemented by every `qv_t` type generated by `bindgen`.
///
/// It binds a C vector type to its element type, so that a [`QVector`] can be converted to and
/// from the matching C type.
///
/// The implementations are generated by `waf-cargo-build`; do not write them by hand.
///
/// # Safety
///
/// The implementor must have the layout of a `qvector_t`, and [`Self::Element`] must be the exact
/// element type of the C vector.
pub unsafe trait QVectorType {
    /// The element type of the C vector.
    type Element;
}

// }}}
// {{{ QVector

/// Wrapper around a C `qv_t` for safe manipulation in Rust.
///
/// See the [module documentation](self) for the allocator and element ownership rules.
#[repr(transparent)]
pub struct QVector<'a, T> {
    qv: qvector_t,

    // `&'a ()` ties the vector to its allocator scope, `T` makes the vector own its elements.
    _marker: PhantomData<(&'a (), T)>,
}

// The C code accesses the vector through a `qvector_t` pointer.
const _: () = {
    assert!(size_of::<QVector<'static, u8>>() == size_of::<qvector_t>());
    assert!(align_of::<QVector<'static, u8>>() == align_of::<qvector_t>());
};

// A `t_pool` vector borrows its `TScope`, which only lives during a closure, and a clone uses
// libc. So a vector with the `'static` lifetime uses libc, the stateless pool of a `'static`
// buffer, or a pool that works from any thread (see the safety rules of the functions that take
// or mutably borrow a C vector). The C code that gets a pointer from `as_mut_c_ptr()` must keep
// the pool.
unsafe impl<T: Send> Send for QVector<'static, T> {}

impl<'a, T> QVector<'a, T> {
    // {{{ Constructors

    /// Create an empty vector allocated by libc.
    pub const fn new() -> Self {
        Self::with_mp(ptr::null_mut())
    }

    /// Create a vector allocated by libc with room for `capacity` elements.
    pub fn with_capacity(capacity: usize) -> Self {
        let mut vec = Self::new();

        vec.reserve(capacity);
        vec
    }

    /// Create an empty vector allocated on the `t_pool` of `t_scope`.
    ///
    /// The vector borrows the [`TScope`], so it is dropped before the scope is popped.
    ///
    /// # Panics
    ///
    /// In debug builds, `t_scope` is not the innermost `t_scope` currently active.
    #[track_caller]
    pub fn t_new(t_scope: &'a TScope) -> Self {
        t_scope.assert_innermost();

        Self::with_mp(unsafe { t_pool() })
    }

    /// Create a vector allocated on the `t_pool` of `t_scope` with room for `capacity` elements.
    ///
    /// # Panics
    ///
    /// In debug builds, `t_scope` is not the innermost `t_scope` currently active.
    #[track_caller]
    pub fn t_with_capacity(t_scope: &'a TScope, capacity: usize) -> Self {
        let mut vec = Self::t_new(t_scope);

        vec.reserve(capacity);
        vec
    }

    /// Clone the vector on the `t_pool` of `t_scope`.
    ///
    /// [`Clone::clone()`] always clones with libc.
    ///
    /// # Panics
    ///
    /// In debug builds, `t_scope` is not the innermost `t_scope` currently active.
    #[track_caller]
    pub fn t_clone<'b>(&self, t_scope: &'b TScope) -> QVector<'b, T>
    where
        T: Clone,
    {
        self.iter().cloned().t_collect(t_scope)
    }

    /// Create an empty vector using a caller-provided buffer.
    ///
    /// This is the equivalent of the C `qv_inita()`. The vector uses `mem_pool_static`, so it
    /// falls back to libc if it grows past the buffer.
    ///
    /// # Panics
    ///
    /// The buffer length does not fit in a C `int`.
    pub fn from_stack_buffer(buffer: &'a mut [MaybeUninit<T>]) -> Self {
        let size = c_int::try_from(buffer.len()).expect("buffer too large for a qvector");

        Self {
            qv: qvector_t {
                tab: buffer.as_mut_ptr().cast::<u8>(),
                mp: &raw mut mem_pool_static,
                len: 0,
                size,
            },
            _marker: PhantomData,
        }
    }

    /// Create an empty vector using the given memory pool.
    const fn with_mp(mp: *mut mem_pool_t) -> Self {
        Self {
            qv: qvector_t {
                tab: ptr::null_mut(),
                mp,
                len: 0,
                size: 0,
            },
            _marker: PhantomData,
        }
    }

    // }}}
    // {{{ Accessors

    /// Get the number of elements of the vector.
    #[inline]
    pub const fn len(&self) -> usize {
        self.qv.len as usize
    }

    /// Check whether the vector is empty.
    #[inline]
    pub const fn is_empty(&self) -> bool {
        self.qv.len == 0
    }

    /// Get the number of elements the vector can hold without reallocating.
    #[inline]
    pub const fn capacity(&self) -> usize {
        self.qv.size as usize
    }

    /// Get the elements of the vector as a slice.
    #[inline]
    pub const fn as_slice(&self) -> &[T] {
        unsafe { slice_from_nullable_raw_parts(self.qv.tab.cast::<T>(), self.len()) }
    }

    /// Get the elements of the vector as a mutable slice.
    #[inline]
    pub const fn as_mut_slice(&mut self) -> &mut [T] {
        unsafe { slice_from_nullable_raw_parts_mut(self.qv.tab.cast::<T>(), self.len()) }
    }

    /// Get a raw pointer to the elements of the vector.
    ///
    /// The pointer is null if the vector never allocated.
    #[inline]
    pub const fn as_ptr(&self) -> *const T {
        self.qv.tab.cast::<T>()
    }

    /// Get a mutable raw pointer to the elements of the vector.
    ///
    /// The pointer is null if the vector never allocated.
    #[inline]
    pub const fn as_mut_ptr(&mut self) -> *mut T {
        self.qv.tab.cast::<T>()
    }

    // }}}
    // {{{ Capacity

    /// Reserve room for at least `additional` more elements.
    ///
    /// The capacity is never reduced.
    ///
    /// # Panics
    ///
    /// The resulting length does not fit in a C `int`.
    pub fn reserve(&mut self, additional: usize) {
        // A wrapped sum would skip the growth that `extend()` relies on.
        let new_len = self
            .len()
            .checked_add(additional)
            .expect("qvector length overflow");

        if new_len <= self.capacity() {
            return;
        }
        Self::assert_c_len(new_len);

        unsafe {
            __qvector_grow(
                &raw mut self.qv,
                size_of::<T>(),
                align_of::<T>(),
                additional as c_int,
            );
        }
    }

    /// Release the memory that the vector does not use.
    pub fn shrink_to_fit(&mut self) {
        unsafe {
            qvector_optimize(&raw mut self.qv, size_of::<T>(), align_of::<T>(), 0, 0);
        }
    }

    // }}}
    // {{{ Mutators

    /// Append an element to the vector.
    ///
    /// # Panics
    ///
    /// The resulting length does not fit in a C `int`.
    pub fn push(&mut self, value: T) {
        let len = self.len();

        // Call C only to grow: a call into C for each element costs more than the write.
        if len < self.capacity() {
            unsafe {
                self.as_mut_ptr().add(len).write(value);
            }
            self.qv.len += 1;
            return;
        }

        assert!(self.qv.len < c_int::MAX, "qvector length overflow");

        let slot = unsafe { qvector_growlen(&raw mut self.qv, size_of::<T>(), align_of::<T>(), 1) };

        unsafe {
            slot.cast::<T>().write(value);
        }
    }

    /// Remove the last element of the vector and return it, or `None` if it is empty.
    pub fn pop(&mut self) -> Option<T> {
        let len = self.len();

        if len == 0 {
            return None;
        }
        self.qv.len -= 1;
        Some(unsafe { self.as_ptr().add(len - 1).read() })
    }

    /// Insert an element at `index`, shifting the following elements to the right.
    ///
    /// # Panics
    ///
    /// `index` is greater than the length, or the resulting length does not fit in a C `int`.
    pub fn insert(&mut self, index: usize, value: T) {
        assert!(index <= self.len(), "insertion index out of bounds");
        assert!(self.qv.len < c_int::MAX, "qvector length overflow");

        let slot = unsafe {
            qvector_splice(
                &raw mut self.qv,
                size_of::<T>(),
                align_of::<T>(),
                index as c_int,
                0,
                ptr::null(),
                1,
            )
        };

        unsafe {
            slot.cast::<T>().write(value);
        }
    }

    /// Remove the element at `index` and return it, shifting the following elements to the left.
    ///
    /// # Panics
    ///
    /// `index` is out of bounds.
    pub fn remove(&mut self, index: usize) -> T {
        assert!(index < self.len(), "removal index out of bounds");

        let value = unsafe { self.as_ptr().add(index).read() };

        unsafe {
            qvector_splice(
                &raw mut self.qv,
                size_of::<T>(),
                align_of::<T>(),
                index as c_int,
                1,
                ptr::null(),
                0,
            );
        }
        value
    }

    /// Remove the element at `index` and return it, replacing it with the last element.
    ///
    /// This does not preserve the order of the elements, but runs in constant time.
    ///
    /// # Panics
    ///
    /// `index` is out of bounds.
    pub fn swap_remove(&mut self, index: usize) -> T {
        let len = self.len();

        assert!(index < len, "swap_remove index out of bounds");

        unsafe {
            let tab = self.as_mut_ptr();
            let value = tab.add(index).read();

            if index + 1 != len {
                ptr::copy_nonoverlapping(tab.add(len - 1), tab.add(index), 1);
            }
            self.qv.len -= 1;
            value
        }
    }

    /// Drop the elements after the first `len` ones.
    ///
    /// This does nothing if `len` is greater than the length.
    pub fn truncate(&mut self, len: usize) {
        let old_len = self.len();

        if len >= old_len {
            return;
        }

        // Shorten the vector first, so that the elements are not dropped twice if dropping one of
        // them panics.
        self.qv.len = len as c_int;

        let tail =
            ptr::slice_from_raw_parts_mut(unsafe { self.as_mut_ptr().add(len) }, old_len - len);

        unsafe {
            ptr::drop_in_place(tail);
        }
    }

    /// Drop every element of the vector.
    ///
    /// The buffer is kept, unless it is large enough that the C code decides to release it.
    pub fn clear(&mut self) {
        self.truncate(0);
        unsafe {
            qvector_reset(&raw mut self.qv, size_of::<T>());
        }
    }

    /// Append a copy of every element of `other` to the vector.
    ///
    /// # Panics
    ///
    /// The resulting length does not fit in a C `int`.
    pub fn extend_from_slice(&mut self, other: &[T])
    where
        T: Copy,
    {
        if other.is_empty() {
            return;
        }

        Self::assert_c_len(self.len() + other.len());

        let extra = Self::to_c_int(other.len());
        let slot =
            unsafe { qvector_growlen(&raw mut self.qv, size_of::<T>(), align_of::<T>(), extra) };

        unsafe {
            ptr::copy_nonoverlapping(other.as_ptr(), slot.cast::<T>(), other.len());
        }
    }

    /// Replace the elements of `range` with a copy of `values`.
    ///
    /// This is the equivalent of the C `qv_splice()`. The removed elements are discarded, which is
    /// why the element type is `Copy`: it has nothing to release.
    ///
    /// Return the inserted elements. [`Vec::splice`] instead yields the removed ones: the C
    /// function overwrites them, so it cannot hand them back.
    ///
    /// # Panics
    ///
    /// `range` is out of bounds, or the resulting length does not fit in a C `int`.
    pub fn splice<R>(&mut self, range: R, values: &[T]) -> &mut [T]
    where
        R: RangeBounds<usize>,
        T: Copy,
    {
        let len = self.len();
        let (pos, rm_len) = Self::resolve_range(&range, len);

        Self::assert_c_len(len - rm_len + values.len());

        // `qvector_splice()` copies the values with `memcpy()`, so they must not overlap the
        // vector. The borrow checker guarantees it: `values` cannot borrow from `self`.
        //
        // An empty slice has a dangling pointer, so pass a null pointer instead: the C code then
        // skips the copy.
        let inserted_values = if values.is_empty() {
            ptr::null()
        } else {
            values.as_ptr().cast::<c_void>()
        };

        unsafe {
            qvector_splice(
                &raw mut self.qv,
                size_of::<T>(),
                align_of::<T>(),
                Self::to_c_int(pos),
                Self::to_c_int(rm_len),
                inserted_values,
                Self::to_c_int(values.len()),
            );
        }

        &mut self.as_mut_slice()[pos..pos + values.len()]
    }

    /// Remove the elements of `range` and return an iterator over them.
    ///
    /// The elements that the iterator does not yield are dropped when it is dropped, and the
    /// remaining elements of the vector are moved back to close the gap.
    ///
    /// # Panics
    ///
    /// `range` is out of bounds.
    pub fn drain<R>(&mut self, range: R) -> Drain<'_, 'a, T>
    where
        R: RangeBounds<usize>,
    {
        let len = self.len();
        let (pos, rm_len) = Self::resolve_range(&range, len);

        // Shorten the vector to the start of the range. The drained elements and the elements
        // after them are now only reachable through the `Drain`, so leaking it leaks them instead
        // of dropping them twice.
        self.qv.len = pos as c_int;

        Drain {
            vec: NonNull::from(self),
            start: pos,
            end: pos + rm_len,
            tail_start: pos + rm_len,
            tail_len: len - pos - rm_len,
            _marker: PhantomData,
        }
    }

    // }}}
    // {{{ C interoperability

    /// Get the vector as a pointer to the matching C `qv_t` type.
    ///
    /// The element type has the layout of the C element type: see [`CRepr`]. The vector keeps the
    /// ownership of its elements, so the C code must only read them.
    #[inline]
    pub const fn as_c_ptr<Q>(&self) -> *const Q
    where
        Q: QVectorType,
        T: CRepr<Q::Element>,
    {
        (&raw const self.qv).cast::<Q>()
    }

    /// Get the vector as a mutable pointer to the matching C `qv_t` type.
    ///
    /// The element type is `Copy`, so the C code cannot make the vector own resources that it
    /// would then have to release. Use [`Self::as_mut_c_ptr_unchecked`] for an owning element
    /// type.
    ///
    /// The C code must keep the memory pool of the vector. A C function that initializes the
    /// vector again, such as `t_qv_init()` on an out parameter, changes its pool: the vector can
    /// then outlive that pool, or move to another thread with it.
    #[inline]
    pub const fn as_mut_c_ptr<Q>(&mut self) -> *mut Q
    where
        Q: QVectorType<Element = T>,
        T: Copy,
    {
        (&raw mut self.qv).cast::<Q>()
    }

    /// Get the vector as a mutable pointer to the matching C `qv_t` type, for any element type.
    ///
    /// # Safety
    ///
    /// The vector owns its elements: it drops them when it is dropped. The C code must leave it
    /// with `len` elements that it is allowed to drop. In particular, a C function that fills the
    /// vector with borrowed values must not be called through this method. The C code must also
    /// keep the memory pool of the vector, see [`Self::as_mut_c_ptr`].
    #[inline]
    pub const unsafe fn as_mut_c_ptr_unchecked<Q>(&mut self) -> *mut Q
    where
        Q: QVectorType<Element = T>,
    {
        (&raw mut self.qv).cast::<Q>()
    }

    /// Borrow a C vector as a [`QVector`].
    ///
    /// The C vector keeps its ownership: the returned reference never drops it.
    ///
    /// # Safety
    ///
    /// `qv` must be a valid C vector: its first `len` elements must be initialized.
    #[inline]
    pub const unsafe fn borrow_c<Q>(qv: &Q) -> &Self
    where
        Q: QVectorType<Element = T>,
    {
        unsafe { &*ptr::from_ref(qv).cast::<Self>() }
    }

    /// Borrow a C vector as a mutable [`QVector`].
    ///
    /// The C vector keeps its ownership: the returned reference never drops it.
    ///
    /// # Safety
    ///
    /// `qv` must be a valid C vector: its first `len` elements must be initialized. Its memory pool
    /// must outlive `'a`, as [`mem::take()`](std::mem::take) can move the vector out of the
    /// reference. If `'a` is `'static`, the pool must also work from any thread, as libc does.
    #[inline]
    pub const unsafe fn borrow_c_mut<Q>(qv: &mut Q) -> &mut Self
    where
        Q: QVectorType<Element = T>,
    {
        unsafe { &mut *ptr::from_mut(qv).cast::<Self>() }
    }

    /// Borrow a C vector through a pointer.
    ///
    /// The element type comes from the pointer, so it never has to be named:
    ///
    /// ```ignore
    /// let vec = unsafe { QVector::from_c_ptr(qv) };  // qv: *const qv_lstr_t
    /// ```
    ///
    /// The C vector keeps its ownership: the returned reference never drops it.
    ///
    /// # Panics
    ///
    /// `qv` is null. Use [`Self::from_c_ptr_opt`] for a pointer that can be null.
    ///
    /// # Safety
    ///
    /// `qv` must point to a valid C vector, whose first `len` elements are initialized, and which
    /// outlives the returned reference.
    #[inline]
    pub unsafe fn from_c_ptr<'x, Q>(qv: *const Q) -> &'x Self
    where
        Q: QVectorType<Element = T>,
    {
        assert!(!qv.is_null(), "QVector::from_c_ptr called with NULL");
        unsafe { &*qv.cast::<Self>() }
    }

    /// Borrow a C vector through a mutable pointer.
    ///
    /// The element type comes from the pointer, so it never has to be named:
    ///
    /// ```ignore
    /// let vec = unsafe { QVector::from_c_ptr_mut(qv) };  // qv: *mut qv_lstr_t
    /// ```
    ///
    /// The C vector keeps its ownership: the returned reference never drops it.
    ///
    /// # Panics
    ///
    /// `qv` is null. Use [`Self::from_c_ptr_mut_opt`] for a pointer that can be null.
    ///
    /// # Safety
    ///
    /// `qv` must point to a valid C vector, whose first `len` elements are initialized, and which
    /// outlives the returned reference. Nothing else may use the vector meanwhile. Its memory pool
    /// must outlive `'a`, as [`mem::take()`](std::mem::take) can move the vector out of the
    /// reference. If `'a` is `'static`, the pool must also work from any thread, as libc does.
    #[inline]
    pub unsafe fn from_c_ptr_mut<'x, Q>(qv: *mut Q) -> &'x mut Self
    where
        Q: QVectorType<Element = T>,
    {
        assert!(!qv.is_null(), "QVector::from_c_ptr_mut called with NULL");
        unsafe { &mut *qv.cast::<Self>() }
    }

    /// Borrow a C vector through a pointer that can be null.
    ///
    /// Return `None` if `qv` is null. Many C functions take a `nullable` vector to mean "do not
    /// report this".
    ///
    /// # Safety
    ///
    /// See [`Self::from_c_ptr`], for a pointer that is not null.
    #[inline]
    pub unsafe fn from_c_ptr_opt<'x, Q>(qv: *const Q) -> Option<&'x Self>
    where
        Q: QVectorType<Element = T>,
    {
        if qv.is_null() {
            return None;
        }
        Some(unsafe { &*qv.cast::<Self>() })
    }

    /// Borrow a C vector through a mutable pointer that can be null.
    ///
    /// Return `None` if `qv` is null.
    ///
    /// # Safety
    ///
    /// See [`Self::from_c_ptr_mut`], for a pointer that is not null.
    #[inline]
    pub unsafe fn from_c_ptr_mut_opt<'x, Q>(qv: *mut Q) -> Option<&'x mut Self>
    where
        Q: QVectorType<Element = T>,
    {
        if qv.is_null() {
            return None;
        }
        Some(unsafe { &mut *qv.cast::<Self>() })
    }

    /// Take the ownership of a C vector, through a pointer.
    ///
    /// The elements are not copied: only the descriptor is moved. `*qv` is left empty, with its
    /// memory pool untouched, so the C code can keep using it and its `qv_wipe()` has nothing left
    /// to release.
    ///
    /// This is the C idiom `*dst = *src; qv_init(src);`.
    ///
    /// # Panics
    ///
    /// `qv` is null.
    ///
    /// # Safety
    ///
    /// `qv` must point to a valid C vector that the caller owns, whose first `len` elements are
    /// initialized. Its memory pool must outlive `'a`. If `'a` is `'static`, the pool must also
    /// work from any thread, as libc does: the vector is then `Send`.
    pub unsafe fn take_from_c_ptr<Q>(qv: *mut Q) -> Self
    where
        Q: QVectorType<Element = T>,
    {
        assert!(!qv.is_null(), "QVector::take_from_c_ptr called with NULL");

        let qv = qv.cast::<qvector_t>();
        let taken = unsafe { qv.read() };

        // Leave an empty vector behind, so that the C code cannot release the buffer a second
        // time. Keep its memory pool: a vector on the `t_pool` must stay on the `t_pool`.
        unsafe {
            qv.write(qvector_t {
                tab: ptr::null_mut(),
                mp: taken.mp,
                len: 0,
                size: 0,
            });
        }

        Self {
            qv: taken,
            _marker: PhantomData,
        }
    }

    /// Give the ownership of the vector to C, through a pointer.
    ///
    /// The elements are not copied: only the descriptor is moved. What `*qv` held is released
    /// first, so nothing leaks. The C code becomes responsible for the buffer.
    ///
    /// # Panics
    ///
    /// `qv` is null.
    ///
    /// # Safety
    ///
    /// `qv` must point to a valid C vector that the caller owns, and must not alias this vector:
    /// releasing what the target held would release the buffer being moved. Writing over an
    /// uninitialized vector is undefined behaviour; use [`Self::into_c`] to build a value from
    /// scratch.
    pub unsafe fn move_into_c_ptr<Q>(self, qv: *mut Q)
    where
        Q: QVectorType<Element = T>,
    {
        assert!(!qv.is_null(), "QVector::move_into_c_ptr called with NULL");

        // Release what the C vector held: its elements, then its buffer.
        unsafe {
            ptr::drop_in_place(qv.cast::<Self>());
        }

        // Do not run the destructor: the C vector now owns the buffer.
        let this = ManuallyDrop::new(self);

        unsafe {
            qv.cast::<Self>().write(ptr::from_ref(&*this).read());
        }
    }

    /// Take ownership of a C vector.
    ///
    /// The elements are not copied: only the descriptor is moved. The vector releases the buffer
    /// that the C code allocated when it is dropped.
    ///
    /// # Safety
    ///
    /// The caller must own `qv`, and the C code must not use it any more. Its first `len` elements
    /// must be initialized, and its memory pool must outlive `'a`. If `'a` is `'static`, the pool
    /// must also work from any thread, as libc does: the vector is then `Send`.
    #[inline]
    pub unsafe fn from_c<Q>(qv: Q) -> Self
    where
        Q: QVectorType<Element = T>,
    {
        const { assert!(size_of::<Q>() == size_of::<Self>()) };
        const { assert!(align_of::<Q>() == align_of::<Self>()) };

        // Do not drop the C vector: this vector now owns the buffer.
        let qv = ManuallyDrop::new(qv);

        unsafe { ptr::from_ref(&*qv).cast::<Self>().read() }
    }

    /// Give ownership of the vector to C.
    ///
    /// The elements are not copied: only the descriptor is moved. The C code becomes responsible
    /// for releasing the buffer, with `qv_wipe()`.
    #[inline]
    pub fn into_c<Q>(self) -> Q
    where
        Q: QVectorType<Element = T>,
    {
        const { assert!(size_of::<Q>() == size_of::<Self>()) };
        const { assert!(align_of::<Q>() == align_of::<Self>()) };

        // Do not run the destructor: the C vector now owns the buffer.
        let this = ManuallyDrop::new(self);

        unsafe { ptr::from_ref(&*this).cast::<Q>().read() }
    }

    // }}}
    // {{{ Rust Vec interoperability

    /// Give C a read-only vector of the elements of `slice`, without a copy.
    ///
    /// The view only holds a C descriptor of the slice: it never grows, drops or frees the
    /// elements. It borrows the slice, so a `Vec`, an array or a part of one can be given to a C
    /// function that takes a `const qv_t(...) *`.
    ///
    /// # Panics
    ///
    /// The length of `slice` does not fit in a C `int`.
    pub fn view(slice: &'a [T]) -> QVectorView<'a, T> {
        // Check the length first: a panic must not drop a vector that holds the slice.
        let len = Self::to_c_int(slice.len());
        let mut vec = Self::new();

        // An empty slice has a dangling pointer: keep the null `tab` of a vector with no buffer.
        if !slice.is_empty() {
            vec.qv.tab = slice.as_ptr().cast_mut().cast::<u8>();
        }
        vec.qv.len = len;
        vec.qv.size = len;
        QVectorView {
            vec: ManuallyDrop::new(vec),
            _slice: PhantomData,
        }
    }

    /// Create a vector on the buffer of `vec`, without a copy.
    ///
    /// The global allocator of Rust is the `malloc()` of the libc pool (see the crate root), so
    /// the vector can grow and release the buffer. A `vec` without a buffer, because it has no
    /// capacity or because its elements have no size, is collected into a new vector.
    ///
    /// # Panics
    ///
    /// The capacity of `vec` does not fit in a C `int`.
    pub fn from_vec(vec: Vec<T>) -> Self {
        if size_of::<T>() == 0 || vec.capacity() == 0 {
            return vec.into_iter().collect();
        }

        let size = Self::to_c_int(vec.capacity());
        let mut vec = ManuallyDrop::new(vec);
        let mut res = Self::new();

        res.qv.tab = vec.as_mut_ptr().cast::<u8>();
        res.qv.len = Self::to_c_int(vec.len());
        res.qv.size = size;
        res
    }

    /// Move the elements into a [`Vec`].
    ///
    /// A vector on the libc pool gives its buffer, without a copy: the global allocator of Rust
    /// is the same `malloc()` (see the crate root), and the libc pool allocates exactly `size`
    /// elements, as a `Vec` does. A vector on another pool, such as the `t_pool`, moves its
    /// elements into a new buffer, and releases its own.
    pub fn into_vec(self) -> Vec<T> {
        let on_libc = self.qv.mp.is_null() || ptr::eq(self.qv.mp, &raw mut mem_pool_libc);

        if !on_libc || size_of::<T>() == 0 || self.capacity() == 0 {
            return self.into_iter().collect();
        }

        let mut this = ManuallyDrop::new(self);

        unsafe { Vec::from_raw_parts(this.as_mut_ptr(), this.len(), this.capacity()) }
    }

    // }}}
    // {{{ Helpers

    /// Convert a length to a C `int`.
    ///
    /// # Panics
    ///
    /// The length does not fit in a C `int`.
    fn to_c_int(len: usize) -> c_int {
        c_int::try_from(len).expect("qvector length overflow")
    }

    /// Check that a length fits in a C `int`.
    ///
    /// # Panics
    ///
    /// The length does not fit in a C `int`.
    fn assert_c_len(len: usize) {
        assert!(c_int::try_from(len).is_ok(), "qvector length overflow");
    }

    /// Resolve a range into a start position and a number of elements.
    ///
    /// # Panics
    ///
    /// The range is out of bounds, or it starts after it ends.
    fn resolve_range<R>(range: &R, len: usize) -> (usize, usize)
    where
        R: RangeBounds<usize>,
    {
        let start = match range.start_bound() {
            Bound::Included(&start) => start,
            Bound::Excluded(&start) => start.checked_add(1).expect("invalid range start"),
            Bound::Unbounded => 0,
        };
        let end = match range.end_bound() {
            Bound::Included(&end) => end.checked_add(1).expect("invalid range end"),
            Bound::Excluded(&end) => end,
            Bound::Unbounded => len,
        };

        assert!(start <= end, "range starts after it ends");
        assert!(end <= len, "range out of bounds");
        (start, end - start)
    }

    // }}}
}

// }}}
// {{{ QVector trait implementations

impl<T> Drop for QVector<'_, T> {
    fn drop(&mut self) {
        // Drop the elements, then release the buffer. `qvector_wipe()` only releases the buffer
        // for the pools that are not frame-based, so this is correct for every allocator.
        let elements = ptr::slice_from_raw_parts_mut(self.as_mut_ptr(), self.len());

        unsafe {
            ptr::drop_in_place(elements);
            qvector_wipe(&raw mut self.qv, size_of::<T>());
        }
    }
}

impl<T> Default for QVector<'_, T> {
    fn default() -> Self {
        Self::new()
    }
}

impl<T> Deref for QVector<'_, T> {
    type Target = [T];

    #[inline]
    fn deref(&self) -> &Self::Target {
        self.as_slice()
    }
}

impl<T> DerefMut for QVector<'_, T> {
    #[inline]
    fn deref_mut(&mut self) -> &mut Self::Target {
        self.as_mut_slice()
    }
}

impl<T> AsRef<[T]> for QVector<'_, T> {
    fn as_ref(&self) -> &[T] {
        self.as_slice()
    }
}

impl<T> AsMut<[T]> for QVector<'_, T> {
    fn as_mut(&mut self) -> &mut [T] {
        self.as_mut_slice()
    }
}

impl<T: fmt::Debug> fmt::Debug for QVector<'_, T> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_list().entries(self.as_slice()).finish()
    }
}

impl<T: PartialEq<U>, U> PartialEq<QVector<'_, U>> for QVector<'_, T> {
    fn eq(&self, other: &QVector<'_, U>) -> bool {
        self.as_slice() == other.as_slice()
    }
}

impl<T: Eq> Eq for QVector<'_, T> {}

impl<T: PartialEq<U>, U> PartialEq<[U]> for QVector<'_, T> {
    fn eq(&self, other: &[U]) -> bool {
        self.as_slice() == other
    }
}

impl<T: PartialEq<U>, U, const N: usize> PartialEq<[U; N]> for QVector<'_, T> {
    fn eq(&self, other: &[U; N]) -> bool {
        self.as_slice() == other.as_slice()
    }
}

/// Clone the vector with libc, whatever the pool of the source.
///
/// A clone that kept the pool of its source could outlive that pool, for example the `t_scope`
/// of a borrowed C vector. [`QVector::t_clone()`] clones on the `t_pool`.
impl<T: Clone> Clone for QVector<'_, T> {
    fn clone(&self) -> Self {
        self.iter().cloned().collect()
    }
}

impl<T> Extend<T> for QVector<'_, T> {
    fn extend<I: IntoIterator<Item = T>>(&mut self, iter: I) {
        let mut iter = iter.into_iter();
        let reserved = iter.size_hint().0;

        // The size hint comes from safe code: bound the unchecked writes by the real room.
        self.reserve(reserved);

        // Write the reserved elements with no capacity check, and set the length once: the
        // compiler can then turn the loop into a vector copy.
        let room = reserved.min(self.capacity() - self.len());
        let dst = unsafe { self.as_mut_ptr().add(self.len()) };
        let mut written = 0;

        for value in iter.by_ref().take(room) {
            unsafe {
                dst.add(written).write(value);
            }
            written += 1;
        }
        self.qv.len += Self::to_c_int(written);

        for value in iter {
            self.push(value);
        }
    }
}

impl<'x, T: Copy + 'x> Extend<&'x T> for QVector<'_, T> {
    fn extend<I: IntoIterator<Item = &'x T>>(&mut self, iter: I) {
        self.extend(iter.into_iter().copied());
    }
}

/// Collect an iterator into a vector allocated by libc.
///
/// Use [`TCollect::t_collect`](crate::mem_stack::TCollect::t_collect) to collect into a vector
/// allocated on a `t_pool`.
impl<T> FromIterator<T> for QVector<'_, T> {
    fn from_iter<I: IntoIterator<Item = T>>(iter: I) -> Self {
        let iter = iter.into_iter();
        let mut vec = Self::with_capacity(iter.size_hint().0);

        vec.extend(iter);
        vec
    }
}

/// Take the buffer of the `Vec`, without a copy: see [`QVector::from_vec()`].
impl<T> From<Vec<T>> for QVector<'_, T> {
    fn from(vec: Vec<T>) -> Self {
        Self::from_vec(vec)
    }
}

/// Move the elements into a `Vec`: see [`QVector::into_vec()`].
impl<T> From<QVector<'_, T>> for Vec<T> {
    fn from(vec: QVector<'_, T>) -> Self {
        vec.into_vec()
    }
}

/// Collect an iterator into a vector allocated on the `t_pool` of `t_scope`.
///
/// This backs [`TCollect::t_collect`](crate::mem_stack::TCollect::t_collect), the `t_pool`
/// counterpart of [`Iterator::collect`], which can only build a vector allocated by libc because
/// it cannot receive a [`TScope`].
impl<'a, T> TFromIterator<'a, T> for QVector<'a, T> {
    #[track_caller]
    fn t_from_iter<I: IntoIterator<Item = T>>(t_scope: &'a TScope, iter: I) -> Self {
        let iter = iter.into_iter();
        let mut vec = Self::t_with_capacity(t_scope, iter.size_hint().0);

        vec.extend(iter);
        vec
    }
}

impl<'x, T> IntoIterator for &'x QVector<'_, T> {
    type Item = &'x T;
    type IntoIter = slice::Iter<'x, T>;

    fn into_iter(self) -> Self::IntoIter {
        self.as_slice().iter()
    }
}

impl<'x, T> IntoIterator for &'x mut QVector<'_, T> {
    type Item = &'x mut T;
    type IntoIter = slice::IterMut<'x, T>;

    fn into_iter(self) -> Self::IntoIter {
        self.as_mut_slice().iter_mut()
    }
}

impl<'a, T> IntoIterator for QVector<'a, T> {
    type Item = T;
    type IntoIter = IntoIter<'a, T>;

    fn into_iter(self) -> Self::IntoIter {
        let end = self.len();

        IntoIter {
            vec: ManuallyDrop::new(self),
            start: 0,
            end,
        }
    }
}

// }}}
// {{{ QVectorView

/// A read-only [`QVector`] over the elements of a slice: see [`QVector::view()`].
///
/// It gives only shared access, so nothing can grow the vector. Its drop releases nothing: the
/// slice keeps its elements and its buffer.
///
/// It moves to another thread only if the slice is `'static` and its elements are `Send` and
/// `Sync`. A view of a shorter borrow cannot move, even to a scoped thread. A view of elements
/// that are not `Sync` cannot move either:
///
/// ```compile_fail
/// use std::cell::Cell;
/// use libcommon_core::qvector::QVector;
///
/// fn send<T: Send>(_: T) {}
///
/// let cells: &'static [Cell<u32>] = Box::leak(Box::new([Cell::new(0)]));
/// send(QVector::view(cells)); // `Cell` is not `Sync`
/// ```
///
/// ```no_run
/// use libcommon_core::qvector::QVector;
///
/// fn send<T: Send>(_: T) {}
///
/// let ids: &'static [u32] = Box::leak(Box::new([1, 2]));
/// send(QVector::view(ids));
/// ```
pub struct QVectorView<'a, T> {
    vec: ManuallyDrop<QVector<'a, T>>,

    /// A `QVector<'static, T>` is `Send`, but the view shares the slice: add the `T: Sync` bound
    /// of `&'a [T]`.
    _slice: PhantomData<&'a [T]>,
}

impl<'a, T> Deref for QVectorView<'a, T> {
    type Target = QVector<'a, T>;

    fn deref(&self) -> &QVector<'a, T> {
        &self.vec
    }
}

// }}}
// {{{ IntoIter

/// Owning iterator over the elements of a [`QVector`].
///
/// It is created by the [`IntoIterator`] implementation of [`QVector`].
pub struct IntoIter<'a, T> {
    vec: ManuallyDrop<QVector<'a, T>>,
    start: usize,
    end: usize,
}

impl<T> Iterator for IntoIter<'_, T> {
    type Item = T;

    fn next(&mut self) -> Option<T> {
        if self.start == self.end {
            return None;
        }

        let value = unsafe { self.vec.as_ptr().add(self.start).read() };

        self.start += 1;
        Some(value)
    }

    fn size_hint(&self) -> (usize, Option<usize>) {
        let remaining = self.end - self.start;

        (remaining, Some(remaining))
    }
}

impl<T> DoubleEndedIterator for IntoIter<'_, T> {
    fn next_back(&mut self) -> Option<T> {
        if self.start == self.end {
            return None;
        }
        self.end -= 1;
        Some(unsafe { self.vec.as_ptr().add(self.end).read() })
    }
}

impl<T> ExactSizeIterator for IntoIter<'_, T> {}

impl<T> FusedIterator for IntoIter<'_, T> {}

impl<T: fmt::Debug> fmt::Debug for IntoIter<'_, T> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_list().entries(self.as_slice()).finish()
    }
}

impl<T> IntoIter<'_, T> {
    /// Get the elements that the iterator did not yield yet.
    #[inline]
    pub fn as_slice(&self) -> &[T] {
        let tab = self.vec.as_ptr();

        if tab.is_null() {
            return &[];
        }

        unsafe { slice::from_raw_parts(tab.add(self.start), self.len_left()) }
    }

    /// Get the number of elements that the iterator did not yield yet.
    #[inline]
    const fn len_left(&self) -> usize {
        self.end - self.start
    }
}

impl<T> Drop for IntoIter<'_, T> {
    fn drop(&mut self) {
        // Drop the elements that were not yielded.
        let tab = self.vec.as_mut_ptr();

        if !tab.is_null() {
            let left =
                ptr::slice_from_raw_parts_mut(unsafe { tab.add(self.start) }, self.len_left());

            unsafe {
                ptr::drop_in_place(left);
            }
        }

        // Every element is dropped: let the vector release its buffer only.
        self.vec.qv.len = 0;
        unsafe {
            ManuallyDrop::drop(&mut self.vec);
        }
    }
}

// }}}
// {{{ Drain

/// Iterator that removes a range of elements from a [`QVector`].
///
/// It is created by [`QVector::drain`].
pub struct Drain<'v, 'a, T> {
    /// The vector being drained.
    ///
    /// Its length is the start of the drained range for as long as this iterator lives.
    vec: NonNull<QVector<'a, T>>,

    /// Position of the next element to yield from the front.
    start: usize,

    /// Position after the next element to yield from the back.
    end: usize,

    /// Position of the first element to move back when this iterator is dropped.
    tail_start: usize,

    /// Number of elements to move back when this iterator is dropped.
    tail_len: usize,

    _marker: PhantomData<&'v mut QVector<'a, T>>,
}

impl<T> Drain<'_, '_, T> {
    /// Get the elements that the iterator did not yield yet.
    #[inline]
    pub fn as_slice(&self) -> &[T] {
        let tab = self.tab();

        if tab.is_null() {
            return &[];
        }

        unsafe { slice::from_raw_parts(tab.add(self.start), self.len_left()) }
    }

    /// Get a pointer to the buffer of the drained vector.
    #[inline]
    fn tab(&self) -> *mut T {
        // The vector is mutably borrowed for the lifetime of this iterator, so nothing else can
        // reference it. Read the field through the pointer to avoid creating a reference.
        unsafe { (*self.vec.as_ptr()).qv.tab.cast::<T>() }
    }

    /// Get the number of elements that the iterator did not yield yet.
    #[inline]
    const fn len_left(&self) -> usize {
        self.end - self.start
    }
}

impl<T> Iterator for Drain<'_, '_, T> {
    type Item = T;

    fn next(&mut self) -> Option<T> {
        if self.start == self.end {
            return None;
        }

        let value = unsafe { self.tab().add(self.start).read() };

        self.start += 1;
        Some(value)
    }

    fn size_hint(&self) -> (usize, Option<usize>) {
        let remaining = self.len_left();

        (remaining, Some(remaining))
    }
}

impl<T> DoubleEndedIterator for Drain<'_, '_, T> {
    fn next_back(&mut self) -> Option<T> {
        if self.start == self.end {
            return None;
        }
        self.end -= 1;
        Some(unsafe { self.tab().add(self.end).read() })
    }
}

impl<T> ExactSizeIterator for Drain<'_, '_, T> {}

impl<T> FusedIterator for Drain<'_, '_, T> {}

impl<T: fmt::Debug> fmt::Debug for Drain<'_, '_, T> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_list().entries(self.as_slice()).finish()
    }
}

impl<T> Drop for Drain<'_, '_, T> {
    fn drop(&mut self) {
        let tab = self.tab();
        let vec = self.vec.as_ptr();

        // Drop the drained elements that were not yielded.
        if self.start < self.end {
            let left =
                ptr::slice_from_raw_parts_mut(unsafe { tab.add(self.start) }, self.len_left());

            unsafe {
                ptr::drop_in_place(left);
            }
        }

        if self.tail_len == 0 {
            return;
        }

        // Move the elements after the drained range back to close the gap, and restore the length
        // of the vector. `ptr::copy()` is a `memmove()`: the two ranges can overlap.
        //
        // The C `qvector_splice()` would do the same move, but it can also reallocate the buffer
        // to release the space that the drained elements used. Do not call it: `Vec::drain()`
        // never reallocates, and the length of the vector currently excludes the tail.
        unsafe {
            let pos = (*vec).len();

            ptr::copy(tab.add(self.tail_start), tab.add(pos), self.tail_len);
            (*vec).qv.len += self.tail_len as c_int;
        }
    }
}

// }}}
// {{{ Tests

#[cfg(test)]
#[allow(clippy::redundant_test_prefix)]
mod tests {
    use std::cell::Cell;
    use std::iter;
    use std::mem;
    use std::os::raw::c_char;
    use std::ptr;
    use std::thread;

    use super::*;
    use crate::bindings::{ctype_isspace, lstr_t, ps_split, qv_lstr_t, qv_str_t, qv_u32_t};
    use crate::lstr::{self, BorrowedUtf8Lstr, OwnedUtf8Lstr, from_str};
    use crate::pstream::pstream_t;

    // {{{ Test helpers

    /// Split a string with the C `ps_split()` into a C vector.
    ///
    /// The returned vector holds values borrowed from `input`.
    fn c_split(input: &str) -> qv_lstr_t {
        let ps = pstream_t::from_bytes(input.as_bytes());
        let mut c_vec: qv_lstr_t = unsafe { mem::zeroed() };

        unsafe {
            ps_split(ps, &raw const ctype_isspace, 0, &raw mut c_vec);
        }
        c_vec
    }

    /// Read the C vector values as Rust strings.
    fn to_strings(values: &[lstr_t]) -> Vec<&str> {
        values
            .iter()
            .map(|raw| unsafe { lstr::from_raw_utf8(*raw).as_str() })
            .collect()
    }

    /// Element type that counts its drops, to check that the vector owns its elements.
    struct DropCounter<'c> {
        counter: &'c Cell<usize>,
    }

    impl Drop for DropCounter<'_> {
        fn drop(&mut self) {
            self.counter.set(self.counter.get() + 1);
        }
    }

    /// Fill a vector with `DropCounter` elements.
    fn push_counters<'c>(
        vec: &mut QVector<'_, DropCounter<'c>>,
        counter: &'c Cell<usize>,
        n: usize,
    ) {
        for _ in 0..n {
            vec.push(DropCounter { counter });
        }
    }

    // }}}
    // {{{ Layout

    #[test]
    fn test_layout() {
        assert_eq!(size_of::<QVector<'static, u32>>(), size_of::<qvector_t>());
        assert_eq!(align_of::<QVector<'static, u32>>(), align_of::<qvector_t>());
    }

    // }}}
    // {{{ Basic operations

    #[test]
    fn test_new_is_empty() {
        let vec = QVector::<u32>::new();

        assert!(vec.is_empty());
        assert_eq!(vec.len(), 0);
        assert_eq!(vec.capacity(), 0);
        assert_eq!(vec.as_slice(), &[] as &[u32]);
        assert!(vec.as_ptr().is_null());
    }

    #[test]
    fn test_default() {
        let vec = QVector::<u32>::default();

        assert!(vec.is_empty());
    }

    #[test]
    fn test_push_pop() {
        let mut vec = QVector::<u32>::new();

        vec.push(1);
        vec.push(2);
        vec.push(3);

        assert_eq!(vec.len(), 3);
        assert!(vec.capacity() >= 3);
        assert_eq!(vec.as_slice(), &[1, 2, 3]);

        assert_eq!(vec.pop(), Some(3));
        assert_eq!(vec.pop(), Some(2));
        assert_eq!(vec.pop(), Some(1));
        assert_eq!(vec.pop(), None);
        assert!(vec.is_empty());
    }

    #[test]
    fn test_push_many_reallocations() {
        let mut vec = QVector::<u64>::new();

        for i in 0..10_000 {
            vec.push(i);
        }

        assert_eq!(vec.len(), 10_000);
        assert_eq!(vec.first(), Some(&0));
        assert_eq!(vec.last(), Some(&9_999));
        assert_eq!(vec.iter().sum::<u64>(), (0..10_000).sum::<u64>());
    }

    #[test]
    fn test_push_in_capacity() {
        let mut vec = QVector::<u32>::with_capacity(4);
        let tab = vec.as_ptr();
        let capacity = vec.capacity();

        for i in 0..capacity {
            vec.push(i as u32);
        }
        assert_eq!(vec.as_ptr(), tab);
        assert_eq!(vec.capacity(), capacity);

        vec.push(42);
        assert!(vec.capacity() > capacity);
        assert_eq!(vec.len(), capacity + 1);
        assert_eq!(vec.first(), Some(&0));
        assert_eq!(vec.last(), Some(&42));
    }

    #[test]
    fn test_with_capacity() {
        let vec = QVector::<u32>::with_capacity(64);

        assert!(vec.is_empty());
        assert!(vec.capacity() >= 64);

        // A zero capacity must not allocate.
        let vec = QVector::<u32>::with_capacity(0);

        assert_eq!(vec.capacity(), 0);
    }

    #[test]
    fn test_reserve_never_shrinks() {
        let mut vec = QVector::<u32>::with_capacity(1024);
        let capacity = vec.capacity();

        vec.push(1);
        vec.reserve(1);

        assert_eq!(vec.capacity(), capacity);
    }

    #[test]
    fn test_insert_remove() {
        let mut vec = QVector::<u32>::new();

        vec.extend_from_slice(&[1, 2, 3]);

        vec.insert(1, 10);
        assert_eq!(vec.as_slice(), &[1, 10, 2, 3]);

        vec.insert(0, 20);
        assert_eq!(vec.as_slice(), &[20, 1, 10, 2, 3]);

        vec.insert(5, 30);
        assert_eq!(vec.as_slice(), &[20, 1, 10, 2, 3, 30]);

        assert_eq!(vec.remove(0), 20);
        assert_eq!(vec.remove(4), 30);
        assert_eq!(vec.as_slice(), &[1, 10, 2, 3]);
    }

    #[test]
    fn test_swap_remove() {
        let mut vec = QVector::<u32>::new();

        vec.extend_from_slice(&[1, 2, 3, 4]);

        assert_eq!(vec.swap_remove(0), 1);
        assert_eq!(vec.as_slice(), &[4, 2, 3]);

        assert_eq!(vec.swap_remove(2), 3);
        assert_eq!(vec.as_slice(), &[4, 2]);
    }

    #[test]
    fn test_truncate_and_clear() {
        let mut vec = QVector::<u32>::new();

        vec.extend_from_slice(&[1, 2, 3, 4, 5]);

        // A length greater than the current one does nothing.
        vec.truncate(10);
        assert_eq!(vec.len(), 5);

        vec.truncate(2);
        assert_eq!(vec.as_slice(), &[1, 2]);

        vec.clear();
        assert!(vec.is_empty());
    }

    #[test]
    fn test_extend_from_slice() {
        let mut vec = QVector::<u32>::new();

        vec.extend_from_slice(&[]);
        assert!(vec.is_empty());

        vec.extend_from_slice(&[1, 2]);
        vec.extend_from_slice(&[3, 4]);
        assert_eq!(vec.as_slice(), &[1, 2, 3, 4]);
    }

    #[test]
    fn test_shrink_to_fit() {
        let mut vec = QVector::<u32>::with_capacity(1024);

        vec.extend_from_slice(&[1, 2, 3]);
        vec.shrink_to_fit();

        assert_eq!(vec.as_slice(), &[1, 2, 3]);
        assert!(vec.capacity() < 1024);
    }

    // }}}
    // {{{ Vec-like behavior

    #[test]
    fn test_deref_slice_api() {
        let mut vec = QVector::<u32>::new();

        vec.extend_from_slice(&[3, 1, 2]);

        // Indexing, iteration and the slice methods come from `Deref<Target = [T]>`.
        assert_eq!(vec[0], 3);
        assert_eq!(vec.first(), Some(&3));
        assert_eq!(vec.last(), Some(&2));
        assert!(vec.contains(&1));
        assert_eq!(vec.iter().copied().max(), Some(3));

        vec.sort_unstable();
        assert_eq!(vec.as_slice(), &[1, 2, 3]);
        assert_eq!(vec.binary_search(&2), Ok(1));

        vec[0] = 10;
        assert_eq!(vec.as_slice(), &[10, 2, 3]);
    }

    #[test]
    fn test_collect_and_extend() {
        let mut vec: QVector<'_, u32> = (0..5).collect();

        assert_eq!(vec.as_slice(), &[0, 1, 2, 3, 4]);

        // `Extend<T>`
        vec.extend(5..7);
        assert_eq!(vec.as_slice(), &[0, 1, 2, 3, 4, 5, 6]);

        // `Extend<&T>`
        vec.extend(&[7, 8]);
        assert_eq!(vec.as_slice(), &[0, 1, 2, 3, 4, 5, 6, 7, 8]);
    }

    #[test]
    fn test_extend_beyond_size_hint() {
        // The lower bound of the size hint is 2: `extend()` writes 2 elements in the reserved
        // room, then pushes the others.
        let iter = ["a", "b"]
            .into_iter()
            .chain(["c", "d", "e"].into_iter().filter(|_| true));
        let mut vec = QVector::<String>::new();

        vec.push("first".to_owned());
        vec.extend(iter.map(str::to_owned));
        assert_eq!(vec.as_slice(), &["first", "a", "b", "c", "d", "e"]);
    }

    #[test]
    #[should_panic(expected = "qvector length overflow")]
    fn test_extend_from_endless_iterator_panics() {
        // Keep the vector in a stack buffer. `Drop` never runs on a `panic = "abort"` profile, so
        // a buffer allocated here would be reported as a leak.
        let mut buffer = [MaybeUninit::<u32>::uninit(); 4];
        let mut vec = QVector::from_stack_buffer(&mut buffer);

        vec.push(1);
        vec.extend(0u32..);
    }

    #[test]
    fn test_iterate_by_reference() {
        let mut vec: QVector<'_, u32> = (0..4).collect();

        assert_eq!((&vec).into_iter().sum::<u32>(), 6);

        for value in &mut vec {
            *value *= 2;
        }
        assert_eq!(vec.as_slice(), &[0, 2, 4, 6]);
    }

    #[test]
    fn test_into_iter() {
        let vec: QVector<'_, u32> = (0..4).collect();

        assert_eq!(vec.into_iter().collect::<Vec<_>>(), vec![0, 1, 2, 3]);

        let vec: QVector<'_, u32> = (0..4).collect();

        assert_eq!(vec.into_iter().rev().collect::<Vec<_>>(), vec![3, 2, 1, 0]);

        let vec: QVector<'_, u32> = (0..4).collect();
        let mut iter = vec.into_iter();

        assert_eq!(iter.len(), 4);
        assert_eq!(iter.next(), Some(0));
        assert_eq!(iter.next_back(), Some(3));
        assert_eq!(iter.as_slice(), &[1, 2]);
        assert_eq!(iter.len(), 2);
    }

    #[test]
    fn test_clone_and_eq() {
        let vec: QVector<'_, u32> = (0..4).collect();
        let clone = vec.clone();

        assert_eq!(vec, clone);
        assert_eq!(vec, [0, 1, 2, 3]);
        assert_eq!(clone.as_slice(), &[0, 1, 2, 3]);
    }

    #[test]
    fn test_debug() {
        let vec: QVector<'_, u32> = (0..3).collect();

        assert_eq!(format!("{vec:?}"), "[0, 1, 2]");
    }

    // }}}
    // {{{ Allocators

    #[test]
    fn test_t_pool() {
        TScope::scope(|t_scope| {
            let mut vec = QVector::<u32>::t_new(t_scope);

            for i in 0..1_000 {
                vec.push(i);
            }

            assert_eq!(vec.len(), 1_000);
            assert_eq!(vec.iter().sum::<u32>(), (0..1_000).sum::<u32>());
        });
    }

    #[test]
    #[cfg(debug_assertions)]
    #[should_panic(expected = "this TScope is not the innermost t_scope")]
    fn test_t_new_from_a_nested_scope_panics() {
        TScope::scope(|outer| {
            TScope::scope(|_inner| {
                let _vec = QVector::<u32>::t_new(outer);
            });
        });
    }

    #[test]
    fn test_t_with_capacity() {
        TScope::scope(|t_scope| {
            let mut vec = QVector::<u32>::t_with_capacity(t_scope, 128);

            assert!(vec.capacity() >= 128);
            vec.extend_from_slice(&[1, 2, 3]);
            assert_eq!(vec.as_slice(), &[1, 2, 3]);
        });
    }

    #[test]
    fn test_clone_uses_libc() {
        TScope::scope(|t_scope| {
            let vec: QVector<'_, u32> = (0..4).t_collect(t_scope);
            let clone = vec.clone();

            assert!(clone.qv.mp.is_null());
            assert_eq!(clone.as_slice(), vec.as_slice());
        });
    }

    #[test]
    fn test_t_clone() {
        let vec: QVector<'_, u32> = (0..4).collect();

        TScope::scope(|t_scope| {
            let clone = vec.t_clone(t_scope);

            assert!(ptr::eq(clone.qv.mp, unsafe { t_pool() }));
            assert_eq!(clone.as_slice(), vec.as_slice());
        });
    }

    #[test]
    fn test_t_from_iter() {
        TScope::scope(|t_scope| {
            let vec = QVector::t_from_iter(t_scope, 0..5u32);

            assert_eq!(vec.as_slice(), &[0, 1, 2, 3, 4]);
        });
    }

    #[test]
    fn test_t_collect() {
        TScope::scope(|t_scope| {
            // The same as `test_t_from_iter`, spelled like a `collect()`.
            let vec: QVector<'_, u32> = (0..5).t_collect(t_scope);

            assert_eq!(vec.as_slice(), &[0, 1, 2, 3, 4]);
        });
    }

    #[test]
    fn test_from_stack_buffer() {
        let mut buffer = [MaybeUninit::<u32>::uninit(); 4];
        let mut vec = QVector::from_stack_buffer(&mut buffer);

        assert_eq!(vec.capacity(), 4);
        vec.extend_from_slice(&[1, 2, 3, 4]);
        assert_eq!(vec.as_slice(), &[1, 2, 3, 4]);

        // Growing past the buffer falls back to libc.
        vec.push(5);
        assert_eq!(vec.as_slice(), &[1, 2, 3, 4, 5]);
        assert!(vec.capacity() > 4);
    }

    // }}}
    // {{{ Element ownership

    #[test]
    fn test_drop_drops_the_elements() {
        let counter = Cell::new(0);

        {
            let mut vec = QVector::new();

            push_counters(&mut vec, &counter, 3);
            assert_eq!(counter.get(), 0);
        }

        assert_eq!(counter.get(), 3);
    }

    #[test]
    fn test_truncate_drops_the_elements() {
        let counter = Cell::new(0);
        let mut vec = QVector::new();

        push_counters(&mut vec, &counter, 5);

        vec.truncate(2);
        assert_eq!(counter.get(), 3);

        vec.clear();
        assert_eq!(counter.get(), 5);
    }

    #[test]
    fn test_pop_moves_the_element_out() {
        let counter = Cell::new(0);
        let mut vec = QVector::new();

        push_counters(&mut vec, &counter, 2);

        let popped = vec.pop();

        assert_eq!(counter.get(), 0);
        drop(popped);
        assert_eq!(counter.get(), 1);

        drop(vec);
        assert_eq!(counter.get(), 2);
    }

    #[test]
    fn test_remove_moves_the_element_out() {
        let counter = Cell::new(0);
        let mut vec = QVector::new();

        push_counters(&mut vec, &counter, 3);

        drop(vec.remove(1));
        assert_eq!(counter.get(), 1);
        assert_eq!(vec.len(), 2);

        drop(vec.swap_remove(0));
        assert_eq!(counter.get(), 2);

        drop(vec);
        assert_eq!(counter.get(), 3);
    }

    #[test]
    fn test_into_iter_drops_the_remaining_elements() {
        let counter = Cell::new(0);
        let mut vec = QVector::new();

        push_counters(&mut vec, &counter, 5);

        let mut iter = vec.into_iter();

        // Consume two elements, and drop them.
        drop(iter.next());
        drop(iter.next());
        assert_eq!(counter.get(), 2);

        // Dropping the iterator drops the three remaining elements exactly once.
        drop(iter);
        assert_eq!(counter.get(), 5);
    }

    #[test]
    fn test_t_pool_drops_the_elements() {
        let counter = Cell::new(0);
        TScope::scope(|t_scope| {
            {
                let mut vec = QVector::t_new(t_scope);

                push_counters(&mut vec, &counter, 3);
            }

            assert_eq!(counter.get(), 3);
        });
    }

    #[test]
    fn test_libc_vector_moves_to_another_thread() {
        let vec: QVector<'static, OwnedUtf8Lstr> = ["hello", "world"]
            .iter()
            .map(|s| from_str(s).dup())
            .collect();

        // The thread reads the vector and drops it.
        let lens = thread::spawn(move || vec.iter().map(OwnedUtf8Lstr::len).collect::<Vec<_>>())
            .join()
            .expect("the thread does not panic");

        assert_eq!(lens, [5, 5]);
    }

    #[test]
    fn test_owned_lstr_vector_as_c_ptr() {
        let vec: QVector<'_, OwnedUtf8Lstr> = ["hello", "world"]
            .iter()
            .map(|s| from_str(s).dup())
            .collect();

        // C reads the owned strings as `lstr_t`, and the vector keeps them.
        let c_vec = vec.as_c_ptr::<qv_lstr_t>();
        let raw = unsafe { QVector::<lstr_t>::from_c_ptr(c_vec) };

        assert_eq!(
            raw.iter()
                .map(|&lstr| unsafe { lstr::from_raw_utf8(lstr).as_str() })
                .collect::<Vec<_>>(),
            ["hello", "world"]
        );
    }

    #[test]
    fn test_borrowed_lstr_vector_as_c_ptr() {
        let vec: QVector<'_, BorrowedUtf8Lstr<'_>> =
            ["hello", "world"].iter().map(|s| from_str(s)).collect();

        // C reads the borrowed strings as `lstr_t`.
        let c_vec = vec.as_c_ptr::<qv_lstr_t>();
        let raw = unsafe { QVector::<lstr_t>::from_c_ptr(c_vec) };

        assert_eq!(
            raw.iter()
                .map(|&lstr| unsafe { lstr::from_raw_utf8(lstr).as_str() })
                .collect::<Vec<_>>(),
            ["hello", "world"]
        );
    }

    #[test]
    fn test_deep_wipe_with_owned_lstr() {
        // `OwnedUtf8Lstr` wipes its buffer when dropped, so the vector behaves like the C
        // `qv_deep_wipe()`.
        let mut vec = QVector::<OwnedUtf8Lstr>::new();

        vec.push(from_str("hello").dup());
        vec.push(from_str("world").dup());

        assert_eq!(vec.len(), 2);
        assert_eq!(
            vec.iter().map(|lstr| &**lstr).collect::<Vec<_>>(),
            ["hello", "world"]
        );
    }

    // }}}
    // {{{ splice

    #[test]
    fn test_splice_replaces_the_range() {
        let mut vec: QVector<'_, u32> = (0..5).collect();

        // Same number of elements in and out.
        assert_eq!(vec.splice(1..3, &[10, 20]), &[10, 20]);
        assert_eq!(vec.as_slice(), &[0, 10, 20, 3, 4]);

        // More elements in than out.
        vec.splice(1..3, &[7, 8, 9]);
        assert_eq!(vec.as_slice(), &[0, 7, 8, 9, 3, 4]);

        // Fewer elements in than out.
        vec.splice(1..4, &[1]);
        assert_eq!(vec.as_slice(), &[0, 1, 3, 4]);
    }

    #[test]
    fn test_splice_inserts_and_removes() {
        let mut vec: QVector<'_, u32> = (0..4).collect();

        // An empty range only inserts.
        vec.splice(2..2, &[10, 11]);
        assert_eq!(vec.as_slice(), &[0, 1, 10, 11, 2, 3]);

        // An empty slice only removes; this is the C `qv_skip()`.
        vec.splice(0..2, &[]);
        assert_eq!(vec.as_slice(), &[10, 11, 2, 3]);

        // Splicing at the end appends.
        let len = vec.len();

        vec.splice(len.., &[4]);
        assert_eq!(vec.as_slice(), &[10, 11, 2, 3, 4]);
    }

    #[test]
    fn test_splice_range_forms() {
        let mut vec: QVector<'_, u32> = (0..4).collect();

        vec.splice(..2, &[9]);
        assert_eq!(vec.as_slice(), &[9, 2, 3]);

        vec.splice(1.., &[8]);
        assert_eq!(vec.as_slice(), &[9, 8]);

        vec.splice(0..=1, &[7, 7, 7]);
        assert_eq!(vec.as_slice(), &[7, 7, 7]);

        vec.splice(.., &[1, 2]);
        assert_eq!(vec.as_slice(), &[1, 2]);

        vec.splice(.., &[]);
        assert!(vec.is_empty());
    }

    #[test]
    fn test_splice_grows_the_vector() {
        let mut vec = QVector::<u32>::new();
        let values: Vec<u32> = (0..1_000).collect();

        vec.splice(.., &values);

        assert_eq!(vec.len(), 1_000);
        assert!(vec.capacity() >= 1_000);
        assert_eq!(vec.as_slice(), values.as_slice());
    }

    #[test]
    fn test_splice_returns_the_inserted_elements() {
        let mut vec: QVector<'_, u32> = (0..4).collect();
        let inserted = vec.splice(1..2, &[0, 0]);

        assert_eq!(inserted.len(), 2);
        inserted[0] = 10;
        inserted[1] = 11;

        assert_eq!(vec.as_slice(), &[0, 10, 11, 2, 3]);
    }

    #[test]
    fn test_splice_on_t_pool() {
        TScope::scope(|t_scope| {
            let mut vec = QVector::t_from_iter(t_scope, 0..4u32);

            vec.splice(1..3, &[9, 9, 9]);
            assert_eq!(vec.as_slice(), &[0, 9, 9, 9, 3]);
        });
    }

    #[test]
    #[should_panic(expected = "range out of bounds")]
    fn test_splice_out_of_bounds() {
        // Leave the vector empty. `Drop` never runs on a `panic = "abort"` profile, so a buffer
        // allocated here would be reported as a leak.
        let mut vec: QVector<'_, u32> = QVector::new();

        vec.splice(0..1, &[]);
    }

    #[test]
    #[should_panic(expected = "range starts after it ends")]
    fn test_splice_reversed_range() {
        // Leave the vector empty. `Drop` never runs on a `panic = "abort"` profile, so a buffer
        // allocated here would be reported as a leak.
        let mut vec: QVector<'_, u32> = QVector::new();

        // Take the bound from the vector so that this is not a constant reversed range.
        let start = vec.len() + 1;

        vec.splice(start..0, &[]);
    }

    // }}}
    // {{{ drain

    #[test]
    fn test_drain_yields_and_removes() {
        let mut vec: QVector<'_, u32> = (0..6).collect();

        assert_eq!(vec.drain(1..4).collect::<Vec<_>>(), vec![1, 2, 3]);
        assert_eq!(vec.as_slice(), &[0, 4, 5]);
    }

    #[test]
    fn test_drain_range_forms() {
        let mut vec: QVector<'_, u32> = (0..4).collect();

        assert_eq!(vec.drain(..2).collect::<Vec<_>>(), vec![0, 1]);
        assert_eq!(vec.as_slice(), &[2, 3]);

        assert_eq!(vec.drain(1..).collect::<Vec<_>>(), vec![3]);
        assert_eq!(vec.as_slice(), &[2]);

        assert_eq!(vec.drain(..).collect::<Vec<_>>(), vec![2]);
        assert!(vec.is_empty());

        // An empty range removes nothing.
        let mut vec: QVector<'_, u32> = (0..2).collect();

        assert_eq!(vec.drain(1..1).count(), 0);
        assert_eq!(vec.as_slice(), &[0, 1]);
    }

    #[test]
    fn test_drain_double_ended() {
        let mut vec: QVector<'_, u32> = (0..6).collect();

        {
            let mut drain = vec.drain(1..5);

            assert_eq!(drain.len(), 4);
            assert_eq!(drain.next(), Some(1));
            assert_eq!(drain.next_back(), Some(4));
            assert_eq!(drain.as_slice(), &[2, 3]);
            assert_eq!(drain.len(), 2);
        }

        // The elements that were not yielded are removed too.
        assert_eq!(vec.as_slice(), &[0, 5]);
    }

    #[test]
    fn test_drain_rev() {
        let mut vec: QVector<'_, u32> = (0..4).collect();

        assert_eq!(vec.drain(..).rev().collect::<Vec<_>>(), vec![3, 2, 1, 0]);
        assert!(vec.is_empty());
    }

    #[test]
    fn test_drain_drops_the_elements_it_does_not_yield() {
        let counter = Cell::new(0);
        let mut vec = QVector::new();

        push_counters(&mut vec, &counter, 5);

        {
            let mut drain = vec.drain(1..4);

            // Yield one element and drop it.
            drop(drain.next());
            assert_eq!(counter.get(), 1);
        }

        // The two remaining drained elements are dropped exactly once.
        assert_eq!(counter.get(), 3);
        assert_eq!(vec.len(), 2);

        drop(vec);
        assert_eq!(counter.get(), 5);
    }

    #[test]
    fn test_drain_keeps_the_tail_alive() {
        let counter = Cell::new(0);
        let mut vec = QVector::new();

        push_counters(&mut vec, &counter, 4);

        // Drain the middle: the last element must be moved back, not dropped.
        drop(vec.drain(1..3));

        assert_eq!(counter.get(), 2);
        assert_eq!(vec.len(), 2);

        drop(vec);
        assert_eq!(counter.get(), 4);
    }

    #[test]
    fn test_drain_leak_is_safe() {
        let counter = Cell::new(0);
        let mut vec = QVector::new();

        push_counters(&mut vec, &counter, 5);

        // Leaking the `Drain` leaks the drained elements and the tail, but the vector stays
        // valid: nothing is dropped twice.
        //
        // `ManuallyDrop` leaks the iterator without running its destructor. Leaving the block
        // releases the borrow on the vector.
        {
            let _leaked = ManuallyDrop::new(vec.drain(1..3));
        }

        assert_eq!(vec.len(), 1);
        assert_eq!(counter.get(), 0);

        drop(vec);
        assert_eq!(counter.get(), 1);
    }

    #[test]
    fn test_drain_on_t_pool() {
        TScope::scope(|t_scope| {
            let mut vec = QVector::t_from_iter(t_scope, 0..6u32);

            assert_eq!(vec.drain(2..4).collect::<Vec<_>>(), vec![2, 3]);
            assert_eq!(vec.as_slice(), &[0, 1, 4, 5]);
        });
    }

    #[test]
    #[should_panic(expected = "range out of bounds")]
    fn test_drain_out_of_bounds() {
        // Leave the vector empty. `Drop` never runs on a `panic = "abort"` profile, so a buffer
        // allocated here would be reported as a leak.
        let mut vec: QVector<'_, u32> = QVector::new();

        drop(vec.drain(0..1));
    }

    // }}}
    // {{{ C interoperability

    #[test]
    fn test_element_types() {
        const fn assert_element<Q, T>()
        where
            Q: QVectorType<Element = T>,
        {
        }

        assert_element::<qv_u32_t, u32>();
        assert_element::<qv_lstr_t, lstr_t>();
        assert_element::<qv_str_t, *mut c_char>();
    }

    #[test]
    fn test_fill_from_c() {
        let input = "one two three";
        let ps = pstream_t::from_bytes(input.as_bytes());
        let mut vec = QVector::<lstr_t>::new();

        // `ps_split()` fills the vector with values borrowed from `input`, so the element type
        // must stay `lstr_t`: the vector only releases its buffer.
        unsafe {
            ps_split(
                ps,
                &raw const ctype_isspace,
                0,
                vec.as_mut_c_ptr::<qv_lstr_t>(),
            );
        }

        assert_eq!(vec.len(), 3);
        assert_eq!(to_strings(&vec), ["one", "two", "three"]);
    }

    #[test]
    fn test_borrow_c() {
        let mut vec = QVector::<u32>::new();

        vec.extend_from_slice(&[1, 2, 3]);

        let c_vec = vec.as_mut_c_ptr::<qv_u32_t>();

        {
            let borrowed = unsafe { QVector::<u32>::borrow_c_mut(&mut *c_vec) };

            assert_eq!(borrowed.as_slice(), &[1, 2, 3]);
            borrowed.push(4);
        }

        // Dropping the borrow must not release the buffer.
        assert_eq!(vec.as_slice(), &[1, 2, 3, 4]);
    }

    #[test]
    fn test_c_vector_derefs_to_a_slice_without_a_copy() {
        let mut c_vec = c_split("one two three");
        let tab = unsafe { c_vec.__bindgen_anon_1.tab };
        let vec = unsafe { QVector::<lstr_t>::borrow_c(&c_vec) };

        // `Deref` gives a slice that points to the buffer of the C vector: no copy.
        let values: &[lstr_t] = vec;

        assert!(ptr::eq(values.as_ptr(), tab));
        assert_eq!(values.len(), 3);
        assert_eq!(to_strings(values), ["one", "two", "three"]);

        // The slice API is available straight on the C vector.
        assert_eq!(vec.first().map(|raw| raw.len), Some(3));
        assert_eq!(vec.iter().map(|raw| raw.len as usize).sum::<usize>(), 11);

        unsafe {
            qvector_wipe(&raw mut c_vec.qv, size_of::<lstr_t>());
        }
    }

    #[test]
    fn test_c_vector_to_rust_vec() {
        let mut c_vec = c_split("one two three");
        let tab = unsafe { c_vec.__bindgen_anon_1.tab };

        {
            let vec = unsafe { QVector::<lstr_t>::borrow_c(&c_vec) };

            // `to_vec()` comes from the slice API and copies the elements into a `Vec`.
            let owned: Vec<lstr_t> = vec.to_vec();

            assert_eq!(owned.len(), 3);
            assert_eq!(to_strings(&owned), ["one", "two", "three"]);

            // The `Vec` has its own buffer, unlike the slice.
            assert!(!ptr::eq(owned.as_ptr(), tab));
        }

        unsafe {
            qvector_wipe(&raw mut c_vec.qv, size_of::<lstr_t>());
        }
    }

    /// Fill a vector the way a C function does: through a pointer.
    ///
    /// # Safety
    ///
    /// `qv` must point to a valid C vector.
    unsafe extern "C" fn fill_like_c(qv: *mut qv_u32_t, count: u32) {
        // The element type comes from the pointer: no type has to be named here.
        let vec = unsafe { QVector::from_c_ptr_mut(qv) };

        for i in 0..count {
            vec.push(i);
        }
    }

    /// Sum a vector the way a C function does: through a const pointer.
    ///
    /// # Safety
    ///
    /// `qv` must point to a valid C vector.
    unsafe extern "C" fn sum_like_c(qv: *const qv_u32_t) -> u32 {
        let vec = unsafe { QVector::from_c_ptr(qv) };

        vec.iter().sum()
    }

    #[test]
    fn test_borrow_through_a_pointer() {
        let mut vec = QVector::<u32>::new();

        // A C prototype takes a pointer, which is what the conversions take.
        unsafe {
            fill_like_c(vec.as_mut_c_ptr(), 5);
        }

        assert_eq!(vec.as_slice(), &[0, 1, 2, 3, 4]);
        assert_eq!(unsafe { sum_like_c(vec.as_c_ptr()) }, 10);
    }

    #[test]
    fn test_borrow_through_a_pointer_is_zero_copy() {
        let mut vec = QVector::<u32>::new();

        vec.extend_from_slice(&[1, 2, 3]);

        let tab = vec.as_ptr();
        let qv = vec.as_mut_c_ptr::<qv_u32_t>();

        {
            let borrowed = unsafe { QVector::from_c_ptr_mut(qv) };

            assert!(ptr::eq(borrowed.as_ptr(), tab));
            borrowed.push(4);
        }

        // Dropping the borrow must not release the buffer.
        assert_eq!(vec.as_slice(), &[1, 2, 3, 4]);
        assert!(ptr::eq(vec.as_ptr(), tab));
    }

    /// C reads a `Vec`, an array or a part of one through a view, without a copy.
    #[test]
    fn test_view_of_a_slice_to_c_without_copy() {
        let vec = vec![1u32, 2, 3];
        let array = [4u32, 5];
        let view = QVector::view(&vec);

        assert!(ptr::eq(view.as_ptr(), vec.as_ptr()));
        assert_eq!(view.len(), 3);
        assert_eq!(unsafe { sum_like_c(view.as_c_ptr()) }, 6);
        assert_eq!(unsafe { sum_like_c(QVector::view(&array).as_c_ptr()) }, 9);
        assert_eq!(
            unsafe { sum_like_c(QVector::view(&vec[1..]).as_c_ptr()) },
            5
        );

        let empty = QVector::<u32>::view(&[]);

        assert!(empty.as_ptr().is_null());
        assert_eq!(unsafe { sum_like_c(empty.as_c_ptr()) }, 0);
    }

    /// The drop of a view releases nothing: the slice keeps its elements and its buffer.
    #[test]
    fn test_view_drops_nothing() {
        let counter = Cell::new(0);
        let vec: Vec<_> = iter::repeat_with(|| DropCounter { counter: &counter })
            .take(3)
            .collect();

        {
            let _view = QVector::view(&vec);
        }
        assert_eq!(counter.get(), 0);
        drop(vec);
        assert_eq!(counter.get(), 3);
    }

    /// C reads a vector of owned values through a view of their slice.
    #[test]
    fn test_view_of_owned_lstr_to_c() {
        let strings: Vec<OwnedUtf8Lstr> =
            ["a", "bc"].into_iter().map(|s| from_str(s).dup()).collect();
        let view = QVector::view(&strings);
        let c_vec = unsafe { &*view.as_c_ptr::<qv_lstr_t>() };
        let lens: Vec<i32> = unsafe { QVector::<lstr_t>::borrow_c(c_vec) }
            .iter()
            .map(|s| s.len)
            .collect();

        assert_eq!(lens, [1, 2]);
    }

    /// A Rust `Vec` gives its buffer to C without a copy.
    #[test]
    fn test_vec_to_c_without_copy() {
        let vec = vec![1u32, 2, 3];
        let tab = vec.as_ptr();
        let mut qvec = QVector::from_vec(vec);

        // C reads the buffer of the `Vec`.
        assert!(ptr::eq(qvec.as_ptr(), tab));
        assert_eq!(unsafe { sum_like_c(qvec.as_c_ptr()) }, 6);

        // C grows it with `realloc()`, and the drop of the vector releases it with `free()`.
        unsafe {
            fill_like_c(qvec.as_mut_c_ptr(), 100);
        }
        assert_eq!(qvec.len(), 103);
        assert_eq!(&qvec[..4], &[1, 2, 3, 0]);
    }

    #[test]
    fn test_empty_vec_to_c() {
        let qvec = QVector::<u32>::from(Vec::new());

        assert!(qvec.is_empty());
        assert_eq!(unsafe { sum_like_c(qvec.as_c_ptr()) }, 0);
    }

    /// A C vector on the libc pool gives its buffer to a Rust `Vec` without a copy.
    #[test]
    fn test_c_to_vec_without_copy() {
        let mut c_vec: qv_u32_t = QVector::<u32>::new().into_c();

        unsafe {
            fill_like_c(&raw mut c_vec, 5);
        }

        let qvec = unsafe { QVector::take_from_c_ptr(&raw mut c_vec) };
        let tab = qvec.as_ptr();
        let mut vec = Vec::from(qvec);

        assert!(ptr::eq(vec.as_ptr(), tab));
        assert_eq!(vec, [0, 1, 2, 3, 4]);

        // `Vec` grows the buffer with `realloc()` and frees it with `free()`.
        vec.extend(5..100);
        assert_eq!(vec.iter().sum::<u32>(), (0..100).sum::<u32>());
    }

    /// A vector on the `t_pool` cannot give its buffer: its elements move to a new one.
    #[test]
    fn test_t_pool_to_vec_moves_the_elements() {
        let counter = Cell::new(0);

        TScope::scope(|t_scope| {
            let mut qvec = QVector::t_new(t_scope);

            push_counters(&mut qvec, &counter, 3);

            let vec = qvec.into_vec();

            assert_eq!(vec.len(), 3);
            assert_eq!(counter.get(), 0);
            drop(vec);
            assert_eq!(counter.get(), 3);
        });
    }

    #[test]
    fn test_take_ownership_through_a_pointer() {
        let mut source = QVector::<u32>::new();

        source.extend_from_slice(&[1, 2, 3]);

        let tab = source.as_ptr();
        let mut c_vec: qv_u32_t = source.into_c();

        // Take the buffer over without copying it.
        let taken = unsafe { QVector::take_from_c_ptr(&raw mut c_vec) };

        assert!(ptr::eq(taken.as_ptr(), tab));
        assert_eq!(taken.as_slice(), &[1, 2, 3]);

        // The C vector is left empty, so wiping it releases nothing.
        {
            let left = unsafe { QVector::<u32>::from_c_ptr(&raw const c_vec) };

            assert!(left.is_empty());
            assert!(left.as_ptr().is_null());
        }
        unsafe {
            qvector_wipe(
                ptr::from_mut(&mut c_vec).cast::<qvector_t>(),
                size_of::<u32>(),
            );
        }

        // `taken` still owns the buffer, and releases it.
        assert_eq!(taken.as_slice(), &[1, 2, 3]);
    }

    #[test]
    fn test_take_ownership_keeps_the_memory_pool() {
        TScope::scope(|t_scope| {
            let mut source = QVector::<u32>::t_new(t_scope);

            source.extend_from_slice(&[1, 2, 3]);

            let mut c_vec: qv_u32_t = source.into_c();
            let taken = unsafe { QVector::take_from_c_ptr(&raw mut c_vec) };

            assert_eq!(taken.as_slice(), &[1, 2, 3]);

            // The emptied vector keeps the `t_pool`, so the C code can keep filling it there.
            let left = unsafe { QVector::<u32>::from_c_ptr_mut(&raw mut c_vec) };

            assert!(ptr::eq(left.qv.mp, unsafe { t_pool() }));
            left.push(9);
            assert_eq!(left.as_slice(), &[9]);
        });
    }

    #[test]
    fn test_move_ownership_through_a_pointer() {
        // A C out parameter: an initialized, empty vector.
        let mut c_vec: qv_u32_t = QVector::<u32>::new().into_c();

        let mut vec = QVector::<u32>::new();

        vec.extend_from_slice(&[4, 5]);

        let tab = vec.as_ptr();

        // Hand the buffer over without copying it.
        unsafe {
            vec.move_into_c_ptr(&raw mut c_vec);
        }

        {
            let moved = unsafe { QVector::<u32>::from_c_ptr(&raw const c_vec) };

            assert!(ptr::eq(moved.as_ptr(), tab));
            assert_eq!(moved.as_slice(), &[4, 5]);
        }

        // The C code owns the buffer now, so it releases it.
        unsafe {
            qvector_wipe(
                ptr::from_mut(&mut c_vec).cast::<qvector_t>(),
                size_of::<u32>(),
            );
        }
    }

    #[test]
    fn test_move_ownership_replaces_the_previous_buffer() {
        let mut target = QVector::<u32>::new();

        target.extend_from_slice(&[1, 2, 3]);

        let old_tab = target.as_ptr();
        let mut c_vec: qv_u32_t = target.into_c();
        let mut vec = QVector::<u32>::new();

        vec.push(9);

        let new_tab = vec.as_ptr();

        assert!(!ptr::eq(old_tab, new_tab));

        // The previous buffer is released; only a build with the address sanitizer can observe the
        // release itself, so check that the buffer of `vec` took its place.
        unsafe {
            vec.move_into_c_ptr(&raw mut c_vec);
        }

        {
            let moved = unsafe { QVector::<u32>::from_c_ptr(&raw const c_vec) };

            assert!(ptr::eq(moved.as_ptr(), new_tab));
            assert_eq!(moved.as_slice(), &[9]);
        }

        unsafe {
            qvector_wipe(
                ptr::from_mut(&mut c_vec).cast::<qvector_t>(),
                size_of::<u32>(),
            );
        }
    }

    #[test]
    fn test_ownership_round_trip_through_pointers() {
        let mut vec = QVector::<u32>::new();

        vec.extend_from_slice(&[1, 2, 3]);

        let tab = vec.as_ptr();
        let mut c_vec: qv_u32_t = QVector::<u32>::new().into_c();

        unsafe {
            vec.move_into_c_ptr(&raw mut c_vec);
        }

        let vec = unsafe { QVector::take_from_c_ptr(&raw mut c_vec) };

        // The buffer never moved, and the C vector is empty again.
        assert!(ptr::eq(vec.as_ptr(), tab));
        assert_eq!(vec.as_slice(), &[1, 2, 3]);
        assert!(unsafe { QVector::<u32>::from_c_ptr(&raw const c_vec) }.is_empty());
    }

    #[test]
    fn test_borrow_a_null_pointer() {
        let null: *mut qv_u32_t = ptr::null_mut();

        assert!(unsafe { QVector::<u32>::from_c_ptr_opt(null.cast_const()) }.is_none());
        assert!(unsafe { QVector::<u32>::from_c_ptr_mut_opt(null) }.is_none());
    }

    #[test]
    #[should_panic(expected = "from_c_ptr_mut called with NULL")]
    fn test_borrow_a_null_pointer_panics() {
        let null: *mut qv_u32_t = ptr::null_mut();

        let _vec = unsafe { QVector::<u32>::from_c_ptr_mut(null) };
    }

    #[test]
    fn test_c_ownership_round_trip_is_zero_copy() {
        let mut vec = QVector::<u32>::new();

        vec.extend_from_slice(&[1, 2, 3]);

        let tab = vec.as_ptr();

        // Give the vector to C: the buffer is not copied, only the descriptor is moved.
        let c_vec: qv_u32_t = vec.into_c();

        assert!(ptr::eq(unsafe { c_vec.__bindgen_anon_1.tab }, tab));
        assert_eq!(unsafe { c_vec.qv.len }, 3);

        // Take it back: still the same buffer, and this vector releases it.
        let vec = unsafe { QVector::<u32>::from_c(c_vec) };

        assert!(ptr::eq(vec.as_ptr(), tab));
        assert_eq!(vec.as_slice(), &[1, 2, 3]);
    }

    #[test]
    fn test_take_ownership_of_a_c_filled_vector() {
        let input = "one two three";
        let c_vec = c_split(input);
        let tab = unsafe { c_vec.__bindgen_anon_1.tab };

        // Adopt the buffer that the C code allocated, without copying it.
        let vec = unsafe { QVector::<lstr_t>::from_c(c_vec) };

        assert!(ptr::eq(vec.as_ptr(), tab));
        assert_eq!(to_strings(&vec), ["one", "two", "three"]);

        // `vec` releases the buffer that the C code allocated.
    }

    #[test]
    fn test_qvector_into_rust_vec() {
        let mut vec = QVector::<u32>::new();

        vec.extend_from_slice(&[1, 2, 3]);

        // Taking ownership of the elements moves them out of the C buffer.
        let owned: Vec<u32> = vec.into_iter().collect();

        assert_eq!(owned, vec![1, 2, 3]);
    }

    // }}}
}

// }}}
