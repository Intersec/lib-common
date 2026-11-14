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

//! Helpers to work with C data: Rust slices from C pointers, and the Rust types that have the
//! layout of a C type.

use std::ptr::NonNull;
use std::slice::{from_raw_parts, from_raw_parts_mut};

// {{{ Slices

/// Create a slice from a potential null pointer and length.
///
/// `std::slice::from_raw_parts()` must be used with a non-null pointer.
/// If the pointer is null, use a dandling non-null pointer.
///
/// # Safety
///
/// See `from_raw_parts.html#safety`, except that `data` can be null.
///
/// # Panics
///
/// `len` must be 0 if `data` is null.
pub const unsafe fn slice_from_nullable_raw_parts<'a, T>(data: *const T, len: usize) -> &'a [T] {
    let mut data = data;

    if data.is_null() {
        assert!(len == 0); // rust-lang#119826
        data = NonNull::dangling().as_ptr();
    }

    unsafe { from_raw_parts(data, len) }
}

/// Create a mutable slice from a potential null pointer and length.
///
/// `std::slice::from_raw_parts_mut()` must be used with a non-null pointer.
/// If the pointer is null, use a dandling non-null pointer.
///
/// # Safety
///
/// See `from_raw_parts_mut.html#safety`, except that `data` can be null.
///
/// # Panics
///
/// `len` must be 0 if `data` is null.
pub const unsafe fn slice_from_nullable_raw_parts_mut<'a, T>(
    data: *mut T,
    len: usize,
) -> &'a mut [T] {
    let mut data = data;

    if data.is_null() {
        assert!(len == 0); // rust-lang#119826
        data = NonNull::dangling().as_ptr();
    }

    unsafe { from_raw_parts_mut(data, len) }
}

// }}}
// {{{ CRepr

/// A Rust type that has the layout of the C type `C`.
///
/// C can read a `Self` as a `C`. So a [`QVector`](crate::qvector::QVector) of `Self` can be passed
/// to C as a vector of `C`, with no copy: see
/// [`QVector::as_c_ptr`](crate::qvector::QVector::as_c_ptr). An owning type keeps the ownership
/// of its values: for example, [`OwnedUtf8Lstr`](crate::lstr::OwnedUtf8Lstr) for `lstr_t`.
///
/// # Safety
///
/// `Self` must have the size, the alignment and the representation of `C`.
pub unsafe trait CRepr<C> {}

unsafe impl<T: Copy> CRepr<T> for T {}

// }}}
