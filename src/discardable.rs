/*
*   Corby
*   Copyright © 2026 NatML Inc. All rights reserved.
*/

//! Native discardable-memory ownership. The allocator is also used by the standalone
//! C client; only runtime registration/lifetime glue lives here.
use crate::{boundary, output, prefix, reference, scheduler, ContextHandle, EngineHandle, Status};
use std::alloc::{alloc as allocate, Layout};
use std::ffi::c_void;
use std::ptr::{self, NonNull};
use std::sync::Arc;

// Frozen provider-request prefix; C reads size-gated callback fields after it.
#[repr(C)]
pub struct Options {
    size: u32,
    abi_version: u32,
    bytes: u64,
    alignment: u64,
}

#[repr(C)]
#[derive(Default)]
pub struct Stats {
    size: u32,
    abi_version: u32,
    limit_bytes: u64,
    committed_bytes: u64,
    resident_bytes: u64,
    protected_bytes: u64,
    free_bytes: u64,
    overhead_bytes: u64,
}

extern "C" {
    fn cor_memory_pool_create(limit: u64, backend: *const c_void, result: *mut *mut c_void) -> i32;
    fn cor_memory_pool_destroy(pool: *mut c_void) -> i32;
    fn cor_memory_owner_create(pool: *mut c_void, result: *mut *mut c_void) -> i32;
    fn cor_memory_owner_destroy(owner: *mut c_void) -> i32;
    fn cor_memory_owner_idle(owner: *mut c_void) -> i32;
    fn cor_memory_owner_retire(owner: *mut c_void) -> i32;
    fn cor_memory_alloc(
        owner: *mut c_void,
        options: *const Options,
        reference: *mut *mut c_void,
        access: *mut *mut c_void,
    ) -> i32;
    fn cor_memory_lock(reference: *const c_void, access: *mut *mut c_void) -> i32;
    fn cor_memory_free(reference: *mut c_void) -> i32;
    fn cor_memory_unlock(access: *mut c_void) -> i32;
    fn cor_memory_data(access: *const c_void) -> *mut c_void;
    fn cor_memory_stats(pool: *mut c_void, result: *mut Stats) -> i32;
    fn cor_memory_usage(owner: *mut c_void, resident: *mut u64, protected: *mut u64) -> i32;
}

fn checked(status: i32) -> Result<(), Status> {
    match status {
        0 => Ok(()),
        1 => Err(Status::InvalidArgument),
        2 => Err(Status::Unsupported),
        3 => Err(Status::Busy),
        7 => Err(Status::Retired),
        9 => Err(Status::NotFound),
        10 => Err(Status::Unavailable),
        12 => Err(Status::LimitExceeded),
        13 => Err(Status::OutOfMemory),
        _ => Err(Status::Internal),
    }
}

fn try_box<T>(value: T) -> Result<Box<T>, Status> {
    let raw = unsafe { allocate(Layout::new::<T>()) }.cast::<T>();
    if raw.is_null() {
        return Err(Status::OutOfMemory);
    }
    unsafe {
        raw.write(value);
        Ok(Box::from_raw(raw))
    }
}

pub(crate) struct Pool(NonNull<c_void>);
// The C allocator serializes metadata and never accesses caller payload bytes.
unsafe impl Send for Pool {}
unsafe impl Sync for Pool {}
impl Pool {
    pub fn new(limit: u64) -> Result<Arc<Self>, Status> {
        let mut pool = ptr::null_mut();
        checked(unsafe { cor_memory_pool_create(limit, ptr::null(), &mut pool) })?;
        Ok(Arc::new(Self(NonNull::new(pool).ok_or(Status::Internal)?)))
    }
    pub fn owner(self: &Arc<Self>) -> Result<Owner, Status> {
        let mut owner = ptr::null_mut();
        checked(unsafe { cor_memory_owner_create(self.0.as_ptr(), &mut owner) })?;
        Ok(Owner {
            raw: NonNull::new(owner).ok_or(Status::Internal)?,
            _pool: self.clone(),
        })
    }
}
impl Drop for Pool {
    fn drop(&mut self) {
        if unsafe { cor_memory_pool_destroy(self.0.as_ptr()) } != 0 {
            // Retain accounting and mappings if the OS cannot release backing.
            eprintln!("Corby: quarantined discardable pool after release failure");
        }
    }
}
pub(crate) struct Owner {
    raw: NonNull<c_void>,
    _pool: Arc<Pool>,
}
unsafe impl Send for Owner {}
unsafe impl Sync for Owner {}
impl Owner {
    pub fn idle(&self) -> Result<(), Status> {
        checked(unsafe { cor_memory_owner_idle(self.raw.as_ptr()) })
    }
    pub fn retire(&self) -> Result<(), Status> {
        checked(unsafe { cor_memory_owner_retire(self.raw.as_ptr()) })
    }
}
impl Drop for Owner {
    fn drop(&mut self) {
        if unsafe { cor_memory_owner_destroy(self.raw.as_ptr()) } != 0 {
            eprintln!("Corby: retained discardable owner with outstanding children");
        }
    }
}

pub struct Reference {
    engine: Arc<scheduler::Engine>,
    raw: *mut c_void,
}
pub struct Access {
    _engine: Arc<scheduler::Engine>,
    raw: *mut c_void,
}

pub unsafe extern "C" fn alloc(
    engine: *const EngineHandle,
    options: *const Options,
    reference_out: *mut *mut Reference,
    access_out: *mut *mut Access,
) -> i32 {
    boundary(|| {
        if !reference_out.is_null() {
            unsafe { reference_out.write(ptr::null_mut()) };
        }
        if !access_out.is_null() {
            unsafe { access_out.write(ptr::null_mut()) };
        }
        unsafe {
            output(reference_out)?;
            output(access_out)?;
            prefix(options, std::mem::size_of::<Options>())?;
        }
        let engine = unsafe { reference(engine)? }.0.clone();
        let owner = engine.discardable.as_ref().ok_or(Status::Unsupported)?;
        let mut ref_handle = try_box(Reference {
            engine: engine.clone(),
            raw: ptr::null_mut(),
        })?;
        let mut access = try_box(Access {
            _engine: engine.clone(),
            raw: ptr::null_mut(),
        })?;
        checked(unsafe {
            cor_memory_alloc(
                owner.raw.as_ptr(),
                options,
                &mut ref_handle.raw,
                &mut access.raw,
            )
        })?;
        unsafe {
            reference_out.write(Box::into_raw(ref_handle));
            access_out.write(Box::into_raw(access));
        }
        Ok(())
    })
}
pub unsafe extern "C" fn lock(reference_in: *const Reference, result: *mut *mut Access) -> i32 {
    boundary(|| {
        unsafe { output(result)? };
        let reference = unsafe { reference(reference_in)? };
        let mut access = try_box(Access {
            _engine: reference.engine.clone(),
            raw: ptr::null_mut(),
        })?;
        checked(unsafe { cor_memory_lock(reference.raw, &mut access.raw) })?;
        unsafe { result.write(Box::into_raw(access)) };
        Ok(())
    })
}
pub unsafe extern "C" fn free(reference_in: *mut Reference) -> i32 {
    boundary(|| {
        if !reference_in.is_null() {
            checked(unsafe { cor_memory_free(reference(reference_in)?.raw) })?;
            unsafe { drop(Box::from_raw(reference_in)) };
        }
        Ok(())
    })
}
pub unsafe extern "C" fn unlock(access: *mut Access) -> i32 {
    boundary(|| {
        if !access.is_null() {
            checked(unsafe { cor_memory_unlock(reference(access)?.raw) })?;
            unsafe { drop(Box::from_raw(access)) };
        }
        Ok(())
    })
}
pub unsafe extern "C" fn data(access: *const Access) -> *mut c_void {
    match unsafe { access.as_ref() } {
        Some(access) => unsafe { cor_memory_data(access.raw) },
        None => ptr::null_mut(),
    }
}
pub unsafe extern "C" fn stats(context: *const ContextHandle, result: *mut Stats) -> i32 {
    boundary(|| {
        unsafe { prefix(result, 8)? };
        let pool = unsafe { reference(context)? }
            .0
            .host_memory
            .as_ref()
            .ok_or(Status::Unsupported)?;
        checked(unsafe { cor_memory_stats(pool.0.as_ptr(), result) })
    })
}
pub unsafe extern "C" fn usage(
    engine: *const EngineHandle,
    resident: *mut u64,
    protected: *mut u64,
) -> i32 {
    boundary(|| {
        let owner = unsafe { reference(engine)? }
            .0
            .discardable
            .as_ref()
            .ok_or(Status::Unsupported)?;
        checked(unsafe { cor_memory_usage(owner.raw.as_ptr(), resident, protected) })
    })
}
