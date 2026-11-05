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

//! Infrastructure for creating C-compatible modules from Rust.
//!
//! This module provides the [`ModuleBuilder`] builder pattern and the [`c_module!`] macro
//! to create modules that can be registered and managed by the C module system.
//!
//! C module methods can be created via the [`c_module_method!`] macro.
//!
//! # Overview
//!
//! The module system allows Rust code to register modules with:
//! - Initialization and shutdown callbacks
//! - Module dependencies
//! - A type-safe context accessible throughout the module's lifetime
//!
//! # Examples
//!
//! ## Module with context and callbacks
//!
//! ```
//! # use std::os::raw::c_void;
//! # use libcommon_core::c_module;
//!
//! #[derive(Default)]
//! struct MyModuleContext {
//!     data: Vec<String>,
//! }
//!
//! c_module!(my_module, MyModuleContext, |builder| {
//!     builder
//!         .initialize(|_ctx: &mut MyModuleContext, _arg: *mut c_void| {
//!             println!("module initialized");
//!         })
//!         .shutdown(|_ctx: &mut MyModuleContext| {
//!             println!("module shutdown");
//!         });
//! });
//!
//! # fn main() {
//! #     my_module_get_module();
//! # }
//! ```
//!
//! ## Module with context and without callbacks
//!
//! ```
//! # use libcommon_core::c_module;
//!
//! #[derive(Default)]
//! struct SimpleContext {
//!     counter: usize,
//! }
//!
//! // No initialization or shutdown needed
//! c_module!(simple_module, SimpleContext);
//!
//! # fn main() {
//! #     simple_module_get_module();
//! # }
//! ```
//!
//! ## Module without context and with callbacks
//!
//! ```
//! # use std::os::raw::c_void;
//! # use libcommon_core::c_module;
//!
//! // No context needed
//! c_module!(my_module, |builder| {
//!     builder
//!         .initialize(|_ctx, _arg: *mut c_void| {
//!             println!("module initialized");
//!         })
//!         .shutdown(|_ctx| {
//!             println!("module shutdown");
//!         });
//! });
//!
//! # fn main() {
//! #     my_module_get_module();
//! # }
//! ```
//!
//! ## Module without context or callbacks
//!
//! ```
//! # use libcommon_core::c_module;
//!
//! // No context, initialization or shutdown needed
//! c_module!(simple_module);
//!
//! # fn main() {
//! #     simple_module_get_module();
//! # }
//! ```

#[doc(inline)]
#[allow(clippy::module_name_repetitions)]
pub use crate::{c_module, c_module_method};

use std::cell::{RefCell, RefMut};
use std::error::Error;
use std::os::raw::{c_int, c_void};
use std::ptr;

use crate::bindings::{
    data_t, log_get_module, module_add_dep, module_implement, module_implement_method_generic,
    module_implement_method_int, module_implement_method_ptr, module_implement_method_void,
    module_method_type_t, module_register, module_run_method,
};
use crate::lstr;

#[cfg(debug_assertions)]
use crate::bindings::thr_assert_is_main_thread;

/// Reexport `module_t` and `module_method_t` as they are heavily used by this module.
#[allow(clippy::module_name_repetitions)]
pub use crate::bindings::{module_method_t, module_t};

// {{{ Internal types

type InitializeFn<T> = Box<dyn Fn(&mut T, *mut c_void) -> Result<(), Box<dyn Error>>>;
type ShutdownFn<T> = Box<dyn Fn(&mut T) -> Result<(), Box<dyn Error>>>;

// }}}
// {{{ Method implementation helpers

// The custom data that C gets for a method. Each one sits alone in a `Box`, so that its address
// stays valid when `method_impls` grows.
struct MethodImpl<T: ModuleContext, F> {
    // The module is static, so it outlives every call from C.
    module: *const InternalModule<T>,
    cb: F,
}

// A `MethodImpl` of any closure type. The module only owns it, to drop the closure with the
// module: C calls the closure through the pointer that `keep_method_impl()` returns.
trait AnyMethodImpl {}

impl<T: ModuleContext, F> AnyMethodImpl for MethodImpl<T, F> {}

// Each closure type gets its own C callback, which knows the type of its custom data.
unsafe extern "C" fn method_impl_void<T: ModuleContext, F: Fn(&mut T)>(custom_data: *mut c_void) {
    let data = unsafe { &*custom_data.cast::<MethodImpl<T, F>>() };
    let module = unsafe { &*data.module };

    (data.cb)(&mut module.ctx());
}

unsafe extern "C" fn method_impl_int<T: ModuleContext, F: Fn(&mut T, c_int)>(
    arg: c_int,
    custom_data: *mut c_void,
) {
    let data = unsafe { &*custom_data.cast::<MethodImpl<T, F>>() };
    let module = unsafe { &*data.module };

    (data.cb)(&mut module.ctx(), arg);
}

unsafe extern "C" fn method_impl_ptr<T: ModuleContext, F: Fn(&mut T, *mut c_void)>(
    arg: *mut c_void,
    custom_data: *mut c_void,
) {
    let data = unsafe { &*custom_data.cast::<MethodImpl<T, F>>() };
    let module = unsafe { &*data.module };

    (data.cb)(&mut module.ctx(), arg);
}

unsafe extern "C" fn method_impl_generic<T: ModuleContext, F: Fn(&mut T, data_t)>(
    arg: data_t,
    custom_data: *mut c_void,
) {
    let data = unsafe { &*custom_data.cast::<MethodImpl<T, F>>() };
    let module = unsafe { &*data.module };

    (data.cb)(&mut module.ctx(), arg);
}

// }}}
// {{{ InternalModule

/// Internal module storage for C module used by the macro `c_module!()`.
///
/// It should not be used directly.
#[allow(clippy::module_name_repetitions)]
#[doc(hidden)]
pub struct InternalModule<T>
where
    T: ModuleContext,
{
    name: &'static str,
    module: *mut module_t,
    initialize: Option<InitializeFn<T>>,
    shutdown: Option<ShutdownFn<T>>,
    method_impls: Vec<Box<dyn AnyMethodImpl>>,
    ctx: Option<RefCell<T>>,
}

impl<T> InternalModule<T>
where
    T: ModuleContext,
{
    /// Create a new internal module in a constant way.
    pub const fn new_const(name: &'static str) -> Self {
        Self {
            name,
            module: ptr::null_mut(),
            initialize: None,
            shutdown: None,
            method_impls: Vec::new(),
            ctx: None,
        }
    }

    /// Create the context and call the initialize closure.
    ///
    /// # Safety
    ///
    /// `this` points to the module of `c_module!()`, in the main thread, and no reference to the
    /// module is alive.
    pub unsafe fn initialize(this: *mut Self, arg: *mut c_void) -> c_int {
        unsafe {
            (*this).ctx = Some(RefCell::new(T::with_arg(arg)));
        }

        // Only shared references to the module live while the closure runs: the `RefCell` of the
        // context catches a closure that gets the context again.
        let this = unsafe { &*this };

        if let Some(f) = &this.initialize
            && let Err(e) = f(&mut this.ctx(), arg)
        {
            eprintln!("error during initialization of module `{}`: {e}", this.name);
            return -1;
        }
        0
    }

    /// Call the shutdown closure and drop the context.
    ///
    /// # Safety
    ///
    /// `this` points to the module of `c_module!()`, in the main thread, and no reference to the
    /// module is alive.
    pub unsafe fn shutdown(this: *mut Self) -> c_int {
        {
            let this = unsafe { &*this };
            // Borrow the context even without a shutdown closure: the take below must not drop a
            // context that a guard still borrows.
            let mut ctx = this.ctx();

            if let Some(f) = &this.shutdown
                && let Err(e) = f(&mut ctx)
            {
                eprintln!("error during shutdown of module `{}`: {e}", this.name);
                return -1;
            }
        }

        // Take the context out before its drop. A drop can run jobs, such as the drop of a
        // `thr::Syn`: a job that calls `get_ctx()` then panics, instead of getting a context that
        // is half dropped.
        drop(unsafe { (*this).ctx.take() });
        0
    }

    /// Get the current module.
    ///
    /// The pointer can be NULL.
    pub fn module(&self) -> *mut module_t {
        #[cfg(debug_assertions)]
        unsafe {
            thr_assert_is_main_thread();
        }
        self.module
    }

    /// Borrow the initialized context.
    ///
    /// # Panics
    ///
    /// Panic if the module has not been initialized, or if the context is already borrowed: a
    /// closure of the module, or the holder of a guard, ran code that gets the context again.
    pub fn ctx(&self) -> RefMut<'_, T> {
        #[cfg(debug_assertions)]
        unsafe {
            thr_assert_is_main_thread();
        }

        self.ctx
            .as_ref()
            .unwrap_or_else(|| {
                panic!("module `{}` is not initialized", self.name);
            })
            .try_borrow_mut()
            .unwrap_or_else(|_| {
                panic!("the context of module `{}` is already borrowed", self.name);
            })
    }
}

// }}}
// {{{ ModuleContext

/// Trait to build a module context.
///
/// For structs that implements `Default`, a blanket implementation is available which ignore
/// `arg`.
#[allow(clippy::module_name_repetitions)]
pub trait ModuleContext {
    /// Build the module context with the argument.
    fn with_arg(arg: *mut c_void) -> Self;
}

/// Blanket implementation for `default` structs which ignore `arg`.
impl<T> ModuleContext for T
where
    T: Default,
{
    fn with_arg(_arg: *mut c_void) -> Self {
        Self::default()
    }
}

// }}}
// {{{ IntoModuleResult

/// Trait for converting a callback return value into a module's result type.
///
/// Implemented for `()` (infallible) and `Result<(), E>` where
/// `E: Into<Box<dyn Error>>`. This allows the `initialize` and `shutdown`
/// callbacks to return either nothing (when they cannot fail) or any
/// `Result<(), E>` without forcing the caller to box the error themselves.
#[allow(clippy::module_name_repetitions)]
pub trait IntoModuleResult {
    /// Convert into a `Result<(), Box<dyn Error>>`.
    ///
    /// # Errors
    ///
    /// Returns the error from the underlying `Result`, boxed into
    /// `Box<dyn Error>`. The unit (`()`) implementation never errors.
    fn into_module_result(self) -> Result<(), Box<dyn Error>>;
}

impl IntoModuleResult for () {
    fn into_module_result(self) -> Result<(), Box<dyn Error>> {
        Ok(())
    }
}

impl<E> IntoModuleResult for Result<(), E>
where
    E: Into<Box<dyn Error>>,
{
    fn into_module_result(self) -> Result<(), Box<dyn Error>> {
        self.map_err(Into::into)
    }
}

// }}}
// {{{ ModuleBuilder

/// Builder for configuring a C module's behavior.
///
/// This builder allows you to specify:
/// - An initialization function called when the module is loaded
/// - A shutdown function called when the module is unloaded
/// - Module dependencies (what this module depends on)
/// - Reverse dependencies (what modules depend on this one)
/// - Method implementations
#[allow(clippy::module_name_repetitions)]
pub struct ModuleBuilder<T>
where
    T: ModuleContext + 'static,
{
    internal_module: &'static mut InternalModule<T>,
}

impl<T> ModuleBuilder<T>
where
    T: ModuleContext,
{
    /// Set the initialize function for the module.
    ///
    /// # Example
    ///
    /// ```
    /// # use libcommon_core::c_module;
    ///
    /// c_module!(my_module, |builder| {
    ///     builder.initialize(|_ctx, _arg| {
    ///         println!("module initialized");
    ///     });
    /// });
    ///
    /// # fn main() {
    /// #     my_module_get_module();
    /// # }
    /// ```
    pub fn initialize<F, R>(&mut self, f: F) -> &mut Self
    where
        F: Fn(&mut T, *mut c_void) -> R + 'static,
        R: IntoModuleResult,
    {
        self.internal_module.initialize =
            Some(Box::new(move |ctx, arg| f(ctx, arg).into_module_result()));
        self
    }

    /// Set the shutdown function for the module.
    ///
    /// # Example
    ///
    /// ```
    /// # use libcommon_core::c_module;
    ///
    /// c_module!(my_module, |builder| {
    ///     builder.shutdown(|_ctx| {
    ///         println!("module shutdown");
    ///     });
    /// });
    ///
    /// # fn main() {
    /// #     my_module_get_module();
    /// # }
    /// ```
    pub fn shutdown<F, R>(&mut self, f: F) -> &mut Self
    where
        F: Fn(&mut T) -> R + 'static,
        R: IntoModuleResult,
    {
        self.internal_module.shutdown = Some(Box::new(move |ctx| f(ctx).into_module_result()));
        self
    }

    /// Add a dependency from this module to an other module.
    ///
    /// # Example
    ///
    /// ```
    /// # use libcommon_core::c_module;
    ///
    /// c_module!(other_module);
    ///
    /// c_module!(my_module, |builder| {
    ///     builder.depends_on(other_module_get_module());
    /// });
    ///
    /// # fn main() {
    /// #     my_module_get_module();
    /// # }
    /// ```
    #[allow(clippy::not_unsafe_ptr_arg_deref)]
    pub fn depends_on(&mut self, dep: *mut module_t) -> &mut Self {
        unsafe {
            module_add_dep(self.internal_module.module, dep);
        }
        self
    }

    /// Add a dependency from an other module to this module.
    ///
    /// # Warning
    ///
    /// Unlike in C where the module builder function is called at the startup of the program
    /// (if the linker does not prune the compilation unit), in Rust, the module builder callback is
    /// called on the first call of `<module_name>_get_module()` function.
    ///
    /// This means that the dependency injection done by using `needed_by()` is only effective
    /// once this module is used with `<module_name>_get_module()` (or the C macro `MODULE()`).
    ///
    /// So, in order to use `needed_by()` from an other module to this module, it is required to
    /// call `other_module_get_module()` at least once before loading this module.
    ///
    /// # Example
    ///
    /// ```
    /// # use libcommon_core::c_module;
    ///
    /// c_module!(other_module);
    ///
    /// c_module!(my_module, |builder| {
    ///     builder.needed_by(other_module_get_module());
    /// });
    ///
    /// # fn main() {
    /// #     my_module_get_module();
    /// # }
    /// ```
    #[allow(clippy::not_unsafe_ptr_arg_deref)]
    pub fn needed_by(&mut self, need: *mut module_t) -> &mut Self {
        unsafe {
            module_add_dep(need, self.internal_module.module);
        }
        self
    }

    // Keep the closure of a method until the module dies, and return the custom data for C.
    fn keep_method_impl<F: 'static>(&mut self, cb: F) -> *mut c_void {
        let data = Box::new(MethodImpl {
            module: &raw const *self.internal_module,
            cb,
        });
        self.internal_module.method_impls.push(data);

        // Take the pointer from the box in the vector: a move of a `Box` invalidates the pointers
        // taken from it before, under the Stacked Borrows model.
        let data = self
            .internal_module
            .method_impls
            .last()
            .expect("the vector holds the box just pushed");

        (&raw const **data).cast::<c_void>().cast_mut()
    }

    /// Implement a VOID method.
    ///
    /// This is the equivalent of the C macro `MODULE_IMPLEMENTS_VOID()`.
    ///
    /// # Safety
    ///
    /// The caller must ensure that `method.type_` is `METHOD_VOID`.
    ///
    /// # Example
    ///
    /// ```
    /// # use libcommon_core::{c_module, c_module_method};
    /// # use libcommon_core::module::{
    /// #     module_require, module_release, method_run_void,
    /// # };
    /// #
    /// c_module_method!(VOID, DEPS_BEFORE, do_something);
    ///
    /// #[derive(Default)]
    /// struct MyCtx { }
    ///
    /// c_module!(my_module, MyCtx, |builder| {
    ///     builder.implement_void(&raw const do_something_method, |_ctx: &mut MyCtx| {
    ///         println!("Done something!");
    ///     });
    /// });
    ///
    /// # fn main() {
    /// #     module_require(my_module_get_module());
    /// #     method_run_void(&raw const do_something_method);
    /// #     module_release(my_module_get_module());
    /// # }
    /// ```
    #[allow(clippy::not_unsafe_ptr_arg_deref)]
    #[allow(clippy::unnecessary_safety_doc)]
    pub fn implement_void<F>(&mut self, method: *const module_method_t, cb: F) -> &mut Self
    where
        F: Fn(&mut T) + 'static,
    {
        let custom_data = self.keep_method_impl(cb);

        unsafe {
            module_implement_method_void(
                self.internal_module.module,
                method,
                Some(method_impl_void::<T, F>),
                custom_data,
            );
        }

        self
    }

    /// Implement an INT method.
    ///
    /// This is the equivalent of the C macro `MODULE_IMPLEMENTS_INT()`.
    ///
    /// # Safety
    ///
    /// The caller must ensure that `method.type_` is `METHOD_INT`.
    ///
    /// # Example
    ///
    /// ```
    /// # use std::os::raw::c_int;
    /// # use libcommon_core::{c_module, c_module_method};
    /// # use libcommon_core::module::{
    /// #     module_require, module_release, method_run_int,
    /// # };
    ///
    /// c_module_method!(INT, DEPS_BEFORE, do_something);
    ///
    /// #[derive(Default)]
    /// struct MyCtx { }
    ///
    /// c_module!(my_module, MyCtx, |builder| {
    ///     builder.implement_int(&raw const do_something_method, |_ctx: &mut MyCtx, a: c_int| {
    ///         println!("Done something! {a}");
    ///     });
    /// });
    ///
    /// # fn main() {
    /// #     module_require(my_module_get_module());
    /// #     method_run_int(&raw const do_something_method, 42);
    /// #     module_release(my_module_get_module());
    /// # }
    /// ```
    #[allow(clippy::not_unsafe_ptr_arg_deref)]
    #[allow(clippy::unnecessary_safety_doc)]
    pub fn implement_int<F>(&mut self, method: *const module_method_t, cb: F) -> &mut Self
    where
        F: Fn(&mut T, c_int) + 'static,
    {
        let custom_data = self.keep_method_impl(cb);

        unsafe {
            module_implement_method_int(
                self.internal_module.module,
                method,
                Some(method_impl_int::<T, F>),
                custom_data,
            );
        }

        self
    }

    /// Implement a PTR method.
    ///
    /// This is the equivalent of the C macro `MODULE_IMPLEMENTS_PTR()`.
    ///
    /// # Safety
    ///
    /// The caller must ensure that `method.type_` is `METHOD_PTR`.
    ///
    /// # Example
    ///
    /// ```
    /// # use std::os::raw::c_void;
    /// # use libcommon_core::{c_module, c_module_method};
    /// # use libcommon_core::module::{
    /// #     module_require, module_release, method_run_ptr,
    /// # };
    ///
    /// c_module_method!(PTR, DEPS_BEFORE, do_something);
    ///
    /// #[derive(Default)]
    /// struct MyCtx { }
    ///
    /// c_module!(my_module, MyCtx, |builder| {
    ///     builder.implement_ptr(
    ///         &raw const do_something_method,
    ///         |_ctx: &mut MyCtx, p: *mut c_void| {
    ///             println!("Done something! {:p}", p);
    ///         },
    ///     );
    /// });
    ///
    /// # fn main() {
    /// #     module_require(my_module_get_module());
    /// #     method_run_ptr(&raw const do_something_method, std::ptr::null_mut());
    /// #     module_release(my_module_get_module());
    /// # }
    /// ```
    #[allow(clippy::not_unsafe_ptr_arg_deref)]
    #[allow(clippy::unnecessary_safety_doc)]
    pub fn implement_ptr<F>(&mut self, method: *const module_method_t, cb: F) -> &mut Self
    where
        F: Fn(&mut T, *mut c_void) + 'static,
    {
        let custom_data = self.keep_method_impl(cb);

        unsafe {
            module_implement_method_ptr(
                self.internal_module.module,
                method,
                Some(method_impl_ptr::<T, F>),
                custom_data,
            );
        }

        self
    }

    /// Implement a GENERIC method.
    ///
    /// This is the equivalent of the C macro `MODULE_IMPLEMENTS_GENERIC()`.
    ///
    /// # Safety
    ///
    /// The caller must ensure that `method.type_` is `METHOD_GENERIC`.
    ///
    /// # Example
    ///
    /// ```
    /// # use libcommon_core::{c_module, c_module_method};
    /// # use libcommon_core::module::{
    /// #     module_require, module_release, method_run_generic,
    /// # };
    /// # use libcommon_core::bindings::data_t;
    ///
    /// c_module_method!(GENERIC, DEPS_BEFORE, do_something);
    ///
    /// #[derive(Default)]
    /// struct MyCtx { }
    ///
    /// c_module!(my_module, MyCtx, |builder| {
    ///     builder.implement_generic(
    ///         &raw const do_something_method,
    ///         |ctx: &mut MyCtx, d: data_t| {
    ///             println!("Done something! {:p}", unsafe { d.ptr });
    ///         },
    ///     );
    /// });
    ///
    /// # fn main() {
    /// #     module_require(my_module_get_module());
    /// #     method_run_generic(&raw const do_something_method,
    /// #                        data_t { ptr: std::ptr::null_mut() } );
    /// #     module_release(my_module_get_module());
    /// # }
    /// ```
    #[allow(clippy::not_unsafe_ptr_arg_deref)]
    #[allow(clippy::unnecessary_safety_doc)]
    pub fn implement_generic<F>(&mut self, method: *const module_method_t, cb: F) -> &mut Self
    where
        F: Fn(&mut T, data_t) + 'static,
    {
        let custom_data = self.keep_method_impl(cb);

        unsafe {
            module_implement_method_generic(
                self.internal_module.module,
                method,
                Some(method_impl_generic::<T, F>),
                custom_data,
            );
        }

        self
    }

    /// Create a new module builder for the given internal module.
    ///
    /// This creates the C module for the internal module.
    /// This is called internally by the `c_module!()` macro.
    ///
    /// It should not be called directly.
    #[doc(hidden)]
    pub fn from_internal_module(
        internal_module: &'static mut InternalModule<T>,
        initialize: unsafe extern "C" fn(*mut c_void) -> c_int,
        shutdown: unsafe extern "C" fn() -> c_int,
    ) -> Self {
        debug_assert!(
            internal_module.module.is_null(),
            "module `{}` has already been created",
            internal_module.name,
        );

        unsafe {
            let ptr = module_register(lstr::raw(internal_module.name));

            module_implement(ptr, Some(initialize), Some(shutdown), log_get_module());
            internal_module.module = ptr;
        }

        Self { internal_module }
    }
}

// }}}
// {{{ c_module!()

/// Creates a C-compatible module with a typed context.
///
/// This macro generates all the necessary boilerplate to register a module
/// with the C module system, including:
/// - A static module context with your custom type
/// - C-compatible `initialize` and `shutdown` functions
/// - A `get_module()` function that returns the module pointer
/// - An exported `<name>_get_module()` function for C code
///
/// # Parameters
///
/// - `$name`: The module name (used for registration and function naming)
/// - `$ctx`: The type of the module context (must implement `Default`)
/// - `$builder`: The identifier for the builder parameter in the configuration block
/// - `$body`: A block that configures the module using the builder
///
/// context, builder and body are optional. If not provided, the module will be registered
/// with no context, initialization or shutdown functions.
///
/// # Context Access
///
/// The closures of the builder get a `&mut` to the context. Elsewhere in the module, `get_ctx()`
/// returns a guard that dereferences to it:
/// ```
/// # use std::cell::RefMut;
/// # use libcommon_core::module::{module_release, module_require};
/// # use libcommon_core::c_module;
///
/// # #[derive(Default)]
/// # struct MyModuleContext {
/// # }
/// #
/// # c_module!(my_module, MyModuleContext);
/// #
/// # fn main() {
/// #     module_require(my_module_get_module());
/// #
/// let ctx: RefMut<'static, MyModuleContext> = my_module_c_mod::get_ctx();
/// #
/// #     drop(ctx);
/// #     module_release(my_module_get_module());
/// # }
/// ```
///
/// The context is in a `RefCell`, so that two `&mut` to it never alias: `get_ctx()` panics
/// while a closure of the module runs, or while a guard lives. Drop the guard before a call that
/// can get the context again, such as a wait that runs the jobs of the main queue.
///
/// # Safety
///
/// The generated code uses `static mut` for the module context and relies on
/// the C module system to ensure proper initialization order and single-threaded
/// access during initialization/shutdown.
///
/// # Example
///
/// See module-level documentation for a complete example.
#[macro_export]
#[allow(clippy::module_name_repetitions)]
macro_rules! c_module {
    ($name:ident, $ctx:ty, |$builder:ident| $body:block) => {
        c_module!(@internal $name, $ctx, |$builder| $body);
    };
    ($name:ident, $ctx:ty) => {
        c_module!(@internal $name, $ctx, |_builder| {});
    };
    ($name:ident, |$builder:ident| $body:block) => {
        c_module!(@internal $name, (), |$builder| $body);
    };
    ($name:ident) => {
        c_module!(@internal $name, (), |_builder| {});
    };
    (@internal $name:ident, $ctx:ty, |$builder:ident| $body:block) => {
        paste::paste! {
            #[allow(static_mut_refs)]
            mod [<$name _c_mod>] {
                use std::os::raw::{c_int, c_void};
                use $crate::module::module_t;

                static mut MODULE:
                    $crate::module::InternalModule<super::[<$name _ModuleContextType>]> =
                        $crate::module::InternalModule::new_const(stringify!($name));

                extern "C" fn initialize(arg: *mut c_void) -> c_int {
                    unsafe { $crate::module::InternalModule::initialize(&raw mut MODULE, arg) }
                }

                extern "C" fn shutdown() -> c_int {
                    unsafe { $crate::module::InternalModule::shutdown(&raw mut MODULE) }
                }

                #[allow(unused)]
                pub(super) fn get_ctx(
                ) -> std::cell::RefMut<'static, super::[<$name _ModuleContextType>]> {
                    unsafe { (*&raw const MODULE).ctx() }
                }

                pub(super) fn get_module() -> *mut module_t {
                    unsafe {
                        if MODULE.module().is_null() {
                            let mut builder = $crate::module::ModuleBuilder::from_internal_module(
                                &mut MODULE, initialize, shutdown);

                            super::[<$name _MODULE_BUILDER_CB>](&mut builder);
                        }
                        MODULE.module()
                    }
                }
            }

            #[allow(non_camel_case_types)]
            type [<$name _ModuleContextType>] = $ctx;

            #[allow(non_upper_case_globals)]
            static [<$name _MODULE_BUILDER_CB>]:
                fn(&mut $crate::module::ModuleBuilder<$ctx>) =
                    |$builder: &mut $crate::module::ModuleBuilder<$ctx>| $body;

            #[doc = concat!(
                "Get the `", stringify!($name), "` module, to pass to `module_require()` and ",
                "`module_release()`.",
            )]
            #[unsafe(no_mangle)]
            #[allow(clippy::macro_metavars_in_unsafe)]
            pub extern "C" fn [<$name _get_module>]() -> *mut $crate::module::module_t {
                [<$name _c_mod>]::get_module()
            }
        }
    };
}

// }}}
// {{{ c_module_method!()

/// Declare and define a C module method.
///
/// This works similarly to the C macro `MODULE_METHOD()` with the same `type` and `order`.
///
/// # Parameters
///
/// - `$type`: The type of the method. See `module_method_type_t`.
/// - `$order`: The order of calls of the implementations. See `module_order_t`.
/// - `$name`: The name of the method.
///
/// # Example
///
/// ```
/// # use libcommon_core::c_module_method;
///
/// c_module_method!(VOID, DEPS_BEFORE, my_method);
///
/// # fn main() { }
/// ```
///
#[macro_export]
#[allow(clippy::module_name_repetitions)]
macro_rules! c_module_method {
    ($type:ident, $order:ident, $name:ident) => {
        paste::paste! {
            #[unsafe(no_mangle)]
            pub static [<$name _method>]: $crate::module::module_method_t =
                $crate::module::module_method_t {
                    type_: $crate::bindings::module_method_type_t::[<METHOD_ $type>],
                    order: $crate::bindings::module_order_t::[<MODULE_ $order>],
                };
        }
    };
}

// }}}
// {{{ Method run functions

/// Run a VOID method.
///
/// This is equivalent of using the C macro `MODULE_METHOD_RUN_VOID()`.
///
/// # Safety
///
/// The caller must ensure that `method.type_` is `METHOD_VOID`.
///
/// # Example
///
/// ```
/// # use libcommon_core::c_module_method;
/// # use libcommon_core::module::method_run_void;
/// #
/// c_module_method!(VOID, DEPS_BEFORE, do_something);
/// #
/// # fn main() {
///
/// method_run_void(&raw const do_something_method);
///
/// # }
/// ```
#[allow(clippy::not_unsafe_ptr_arg_deref)]
#[allow(clippy::unnecessary_safety_doc)]
pub fn method_run_void(method: *const module_method_t) {
    unsafe {
        let data = data_t {
            ptr: ptr::null_mut(),
        };

        debug_assert_eq!((*method).type_, module_method_type_t::METHOD_VOID);
        module_run_method(method, data);
    }
}

/// Run a PTR method.
///
/// This is equivalent of using the C macro `MODULE_METHOD_RUN_PTR()`.
///
/// # Safety
///
/// The caller must ensure that `method.type_` is `METHOD_PTR`.
///
/// # Example
///
/// ```
/// # use libcommon_core::c_module_method;
/// # use libcommon_core::module::method_run_ptr;
/// #
/// c_module_method!(PTR, DEPS_BEFORE, do_something);
/// #
/// # fn main() {
///
/// method_run_ptr(&raw const do_something_method, std::ptr::null_mut());
///
/// # }
/// ```
#[allow(clippy::not_unsafe_ptr_arg_deref)]
#[allow(clippy::unnecessary_safety_doc)]
pub fn method_run_ptr(method: *const module_method_t, arg: *mut c_void) {
    unsafe {
        let data = data_t { ptr: arg };

        debug_assert_eq!((*method).type_, module_method_type_t::METHOD_PTR);
        module_run_method(method, data);
    }
}

/// Run an INT method.
///
/// This is equivalent of using the C macro `MODULE_METHOD_RUN_INT()`.
///
/// # Safety
///
/// The caller must ensure that `method.type_` is `METHOD_INT`.
///
/// # Example
///
/// ```
/// # use libcommon_core::c_module_method;
/// # use libcommon_core::module::method_run_int;
/// #
/// c_module_method!(INT, DEPS_BEFORE, do_something);
/// #
/// # fn main() {
///
/// method_run_int(&raw const do_something_method, 42);
///
/// # }
/// ```
#[allow(clippy::not_unsafe_ptr_arg_deref)]
#[allow(clippy::unnecessary_safety_doc)]
pub fn method_run_int(method: *const module_method_t, arg: c_int) {
    unsafe {
        let data = data_t { u32_: arg as u32 };

        debug_assert_eq!((*method).type_, module_method_type_t::METHOD_INT);
        module_run_method(method, data);
    }
}

/// Run a GENERIC method.
///
/// This is equivalent of using the C macro `MODULE_METHOD_RUN()`.
///
/// # Safety
///
/// The caller must ensure that `method.type_` is `METHOD_GENERIC`.
///
/// # Example
///
/// ```
/// # use libcommon_core::c_module_method;
/// # use libcommon_core::module::method_run_generic;
/// # use libcommon_core::bindings::data_t;
/// #
/// c_module_method!(GENERIC, DEPS_BEFORE, do_something);
/// #
/// # fn main() {
///
/// let data = data_t { u64_: 15158448 };
/// method_run_generic(&raw const do_something_method, data);
///
/// # }
/// ```
#[allow(clippy::not_unsafe_ptr_arg_deref)]
#[allow(clippy::unnecessary_safety_doc)]
pub fn method_run_generic(method: *const module_method_t, arg: data_t) {
    unsafe {
        debug_assert_eq!((*method).type_, module_method_type_t::METHOD_GENERIC);
        module_run_method(method, arg);
    }
}

// }}}
// {{{ Module require/release/provide functions

/// Safe wrapper around `module_require()`.
///
/// # Example
///
/// ```
/// # use libcommon_core::c_module;
/// # use libcommon_core::module::{module_require, module_release};
///
/// c_module!(my_module);
///
/// # fn main() {
///
/// module_require(my_module_get_module());
///
/// # module_release(my_module_get_module());
/// # }
/// ```
#[allow(clippy::not_unsafe_ptr_arg_deref)]
#[allow(clippy::module_name_repetitions)]
pub fn module_require(module: *mut module_t) {
    use crate::bindings::module_require as c_module_require;

    unsafe {
        c_module_require(module);
    }
}

/// Safe wrapper around `module_release()`.
///
/// # Example
///
/// ```
/// # use libcommon_core::c_module;
/// # use libcommon_core::module::{module_require, module_release};
///
/// c_module!(my_module);
///
/// # fn main() {
/// #
/// # module_require(my_module_get_module());
///
/// module_release(my_module_get_module());
///
/// # }
/// ```
#[allow(clippy::not_unsafe_ptr_arg_deref)]
#[allow(clippy::module_name_repetitions)]
pub fn module_release(module: *mut module_t) {
    use crate::bindings::module_release as c_module_release;

    unsafe {
        c_module_release(module);
    }
}

/// Safe wrapper around `module_provide()`.
///
/// # Warning
///
/// You need to make sure that the argument must live at least until the module is initialized.
///
/// # Example
///
/// ```
/// # use std::os::raw::c_void;
/// # use libcommon_core::c_module;
/// # use libcommon_core::module::{module_require, module_release, module_provide};
///
/// c_module!(my_module);
///
/// static mut MY_ARG: u32 = 12;
///
/// # fn main() {
///
/// module_provide(my_module_get_module(), &raw mut MY_ARG as *mut c_void);
///
/// # module_require(my_module_get_module());
/// #
/// # module_release(my_module_get_module());
/// # }
/// ```
#[allow(clippy::not_unsafe_ptr_arg_deref)]
#[allow(clippy::module_name_repetitions)]
pub fn module_provide(module: *mut module_t, arg: *mut c_void) {
    use crate::bindings::module_provide as c_module_provide;

    unsafe {
        c_module_provide(module, arg);
    }
}

// }}}
// {{{ Module helpers

/// Safe wrapper around `module_is_loaded()`.
///
/// # Example
///
/// ```
/// # use libcommon_core::c_module;
/// # use libcommon_core::module::{module_require, module_release, module_is_loaded};
/// #
/// # c_module!(my_module);
/// #
/// # fn main() {
///
/// module_require(my_module_get_module());
///
/// assert!(module_is_loaded(my_module_get_module()));
///
/// # module_release(my_module_get_module());
/// # }
/// ```
#[allow(clippy::not_unsafe_ptr_arg_deref)]
#[allow(clippy::module_name_repetitions)]
pub fn module_is_loaded(module: *mut module_t) -> bool {
    use crate::bindings::module_is_loaded as c_module_is_loaded;

    unsafe { c_module_is_loaded(module) }
}

/// Safe wrapper around `module_is_initializing()`.
///
/// # Example
///
/// ```
/// # use libcommon_core::c_module;
/// # use libcommon_core::module::{module_require, module_release, module_is_initializing};
/// #
/// # c_module!(my_module);
/// #
/// # fn main() {
///
/// module_require(my_module_get_module());
///
/// assert!(!module_is_initializing(my_module_get_module()));
///
/// # module_release(my_module_get_module());
/// # }
/// ```
#[allow(clippy::not_unsafe_ptr_arg_deref)]
#[allow(clippy::module_name_repetitions)]
pub fn module_is_initializing(module: *mut module_t) -> bool {
    use crate::bindings::module_is_initializing as c_module_is_initializing;

    unsafe { c_module_is_initializing(module) }
}

/// Safe wrapper around `module_is_shutting_down()`.
///
/// # Example
///
/// ```
/// # use libcommon_core::c_module;
/// # use libcommon_core::module::{module_require, module_release, module_is_shutting_down};
/// #
/// # c_module!(my_module);
/// #
/// # fn main() {
///
/// module_require(my_module_get_module());
///
/// assert!(!module_is_shutting_down(my_module_get_module()));
///
/// # module_release(my_module_get_module());
/// # }
/// ```
#[allow(clippy::not_unsafe_ptr_arg_deref)]
#[allow(clippy::module_name_repetitions)]
pub fn module_is_shutting_down(module: *mut module_t) -> bool {
    use crate::bindings::module_is_shutting_down as c_module_is_shutting_down;

    unsafe { c_module_is_shutting_down(module) }
}

/// Safe wrapper around `module_get_name()`.
///
/// # Example
///
/// ```
/// # use libcommon_core::c_module;
/// # use libcommon_core::module::{module_require, module_release, module_get_name};
/// # use libcommon_core::lstr;
/// #
/// # c_module!(my_module);
/// #
/// # fn main() {
///
/// module_require(my_module_get_module());
///
/// assert_eq!(module_get_name(my_module_get_module()), "my_module");
///
/// # module_release(my_module_get_module());
/// # }
/// ```
#[allow(clippy::not_unsafe_ptr_arg_deref)]
#[allow(clippy::module_name_repetitions)]
pub fn module_get_name(module: *mut module_t) -> &'static str {
    use crate::bindings::module_get_name as c_module_get_name;

    #[allow(clippy::similar_names)]
    unsafe {
        let name_c_char = c_module_get_name(module);
        let name_lstr = lstr::from_ptr(name_c_char);

        name_lstr.as_str_unchecked()
    }
}

// }}}
// {{{ Tests

#[cfg(test)]
mod test {
    use std::io;
    use std::os::raw::{c_int, c_void};
    use std::ptr;

    use crate::bindings::data_t;
    use crate::module::{
        InternalModule, method_run_generic, method_run_int, method_run_ptr, method_run_void,
        module_is_loaded, module_provide, module_release, module_require,
    };
    use crate::test_sync::c_event_loop_guard;

    c_module_method!(VOID, DEPS_BEFORE, void);
    c_module_method!(INT, DEPS_BEFORE, int);
    c_module_method!(PTR, DEPS_BEFORE, ptr);
    c_module_method!(GENERIC, DEPS_BEFORE, generic);
    c_module_method!(VOID, DEPS_BEFORE, other_void);

    static mut SHUTDOWN_MY_MODULE: bool = false;

    #[derive(Default)]
    struct ModuleCtx {
        init: u32,
        void: bool,
        int: c_int,
        ptr: *mut c_void,
        generic: u32,
        other_void: bool,
    }

    c_module!(depend_on_module, ModuleCtx, |builder| {
        builder.initialize(|ctx, arg| {
            ctx.init = arg.is_null().into();
        });
    });

    c_module!(my_module, ModuleCtx, |builder| {
        builder
            .depends_on(depend_on_module_get_module())
            .initialize(|ctx, arg| -> Result<(), io::Error> {
                let arg_u32 = arg as *const u32;
                if !arg_u32.is_null() {
                    ctx.init = unsafe { *arg_u32 };
                }
                Ok(())
            })
            .shutdown(|_ctx| unsafe {
                SHUTDOWN_MY_MODULE = true;
            })
            .implement_void(&raw const void_method, |ctx| {
                ctx.void = true;
            })
            .implement_int(&raw const int_method, |ctx, arg| {
                ctx.int = arg;
            })
            .implement_ptr(&raw const ptr_method, |ctx, arg| {
                ctx.ptr = arg;
            })
            .implement_generic(&raw const generic_method, |ctx, arg| {
                ctx.generic = unsafe { arg.u32_ };
            })
            // The fifth implementation grows the vector of the closures.
            .implement_void(&raw const other_void_method, |ctx| {
                ctx.other_void = true;
            });
    });

    c_module!(needed_by_module, ModuleCtx, |builder| {
        builder.needed_by(my_module_get_module()).implement_int(
            &raw const int_method,
            |ctx, arg| {
                ctx.int = arg;
            },
        );
    });

    #[test]
    fn module() {
        let _guard = c_event_loop_guard();
        let mut ptr_data: u32 = 20;

        // Required to inject the dependency.
        needed_by_module_get_module();

        // Provide the argument to initialize for my_module.
        module_provide(my_module_get_module(), &raw mut ptr_data as *mut c_void);

        // Check that the three modules are not loaded.
        assert!(!module_is_loaded(my_module_get_module()));
        assert!(!module_is_loaded(depend_on_module_get_module()));
        assert!(!module_is_loaded(needed_by_module_get_module()));

        // Require the three modules through dependencies.
        module_require(my_module_get_module());

        // Check that the three modules are loaded.
        assert!(module_is_loaded(my_module_get_module()));
        assert!(module_is_loaded(depend_on_module_get_module()));
        assert!(module_is_loaded(needed_by_module_get_module()));

        // Check that the modules are initialized according to the provided arguments.
        assert_eq!(my_module_c_mod::get_ctx().init, 20);
        assert_eq!(depend_on_module_c_mod::get_ctx().init, 1);
        assert_eq!(needed_by_module_c_mod::get_ctx().init, 0);

        // Call the methods.
        method_run_void(&raw const void_method);
        method_run_int(&raw const int_method, 10);
        method_run_ptr(&raw const ptr_method, &raw mut ptr_data as *mut c_void);

        let data = data_t { u32_: 48448 };
        method_run_generic(&raw const generic_method, data);
        method_run_void(&raw const other_void_method);

        // Check the data for my_module.
        assert!(my_module_c_mod::get_ctx().void);
        assert!(my_module_c_mod::get_ctx().other_void);
        assert_eq!(my_module_c_mod::get_ctx().int, 10);
        assert_eq!(
            my_module_c_mod::get_ctx().ptr,
            &raw mut ptr_data as *mut c_void
        );
        assert_eq!(my_module_c_mod::get_ctx().generic, 48448);

        // Check the data for depend_on_module.
        assert!(!depend_on_module_c_mod::get_ctx().void);
        assert_eq!(depend_on_module_c_mod::get_ctx().int, 0);
        assert_eq!(depend_on_module_c_mod::get_ctx().ptr, ptr::null_mut());
        assert_eq!(depend_on_module_c_mod::get_ctx().generic, 0);

        // Check the data for needed_by_module_c_mod.
        assert!(!needed_by_module_c_mod::get_ctx().void);
        assert_eq!(needed_by_module_c_mod::get_ctx().int, 10);
        assert_eq!(needed_by_module_c_mod::get_ctx().ptr, ptr::null_mut());
        assert_eq!(needed_by_module_c_mod::get_ctx().generic, 0);

        // Try running `int_method` again.
        method_run_int(&raw const int_method, 40);
        assert_eq!(my_module_c_mod::get_ctx().int, 40);
        assert_eq!(depend_on_module_c_mod::get_ctx().int, 0);
        assert_eq!(needed_by_module_c_mod::get_ctx().int, 40);

        // Release the three modules.
        module_release(my_module_get_module());

        // Check that the three modules are not longer loaded, and the shutdown callback as been
        // called.
        assert!(!module_is_loaded(my_module_get_module()));
        assert!(!module_is_loaded(depend_on_module_get_module()));
        assert!(!module_is_loaded(needed_by_module_get_module()));
        assert!(unsafe { SHUTDOWN_MY_MODULE });
    }

    #[test]
    #[should_panic(expected = "the context of module `borrowed_module` is already borrowed")]
    fn get_ctx_twice_panics() {
        let _guard = c_event_loop_guard();

        // Keep the module out of C: after the expected panic, the test harness calls `exit()`,
        // and the C destructor would shut down a module whose context is still borrowed. The
        // test stays in Rust: a panic cannot unwind out of the C trampoline of a method.
        let mut local = InternalModule::<ModuleCtx>::new_const("borrowed_module");
        let module = &raw mut local;

        unsafe {
            InternalModule::initialize(module, ptr::null_mut());
        }
        let _ctx = unsafe { (*module).ctx() };
        let _again = unsafe { (*module).ctx() };
    }

    #[test]
    #[should_panic(expected = "the context of module `local_module` is already borrowed")]
    fn shutdown_borrowed_ctx_panics() {
        let _guard = c_event_loop_guard();

        // The module has no shutdown closure: its shutdown must still check the borrow before it
        // drops the context. The test calls `shutdown()` from Rust: a panic cannot unwind out of
        // the C trampoline of `module_release()`.
        let mut local = InternalModule::<ModuleCtx>::new_const("local_module");
        let module = &raw mut local;

        unsafe {
            InternalModule::initialize(module, ptr::null_mut());
        }
        let _ctx = unsafe { (*module).ctx() };
        unsafe {
            InternalModule::shutdown(module);
        }
    }
}

// }}}
