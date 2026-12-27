// SPDX-License-Identifier: BSD-3-Clause
//
// Demo `ProcessingModule` impl. The C ztest invokes the function pointers
// stored in `rust_demo_module_interface` directly and checks the return
// codes match what the Rust trait impl returns.

#![no_std]

use core::sync::atomic::{AtomicU32, Ordering};

use sof_module::{
    define_module, err, ModuleHandle, ProcessingModule, StreamCtx,
};

#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    loop {}
}

/// Instances that were not dropped yet, read by the test.
#[unsafe(no_mangle)]
pub static rust_demo_live: AtomicU32 = AtomicU32::new(0);

pub struct DemoMod {
    /// Low 16 bits of the last accepted config param.
    param: AtomicU32,
}

impl Drop for DemoMod {
    fn drop(&mut self) {
        rust_demo_live.fetch_sub(1, Ordering::Relaxed);
    }
}

impl ProcessingModule for DemoMod {
    // Wire only the slots we actually implement; the macro leaves the rest
    // as `None` so the C side sees null function pointers (= "not provided").
    const HAS_PROCESS: bool = true;
    const HAS_RESET: bool = true;
    const HAS_FREE: bool = true;
    const HAS_TRIGGER: bool = true;
    const HAS_SET_CONFIG_PARAM: bool = true;

    /// Number of process() calls since the last reset().
    type Stream = i32;

    fn init(_handle: &ModuleHandle) -> Result<(Self, i32), i32> {
        rust_demo_live.fetch_add(1, Ordering::Relaxed);
        Ok((DemoMod { param: AtomicU32::new(0) }, 0))
    }

    /// Return the call count plus the config param, to check that both are
    /// kept for each instance.
    fn process(
        &self,
        calls: &mut i32,
        _handle: &ModuleHandle,
        _ctx: StreamCtx,
    ) -> Result<(), i32> {
        *calls += 1;
        Err(*calls + self.param.load(Ordering::Relaxed) as i32)
    }

    fn reset(&self, calls: &mut i32, _handle: &ModuleHandle) -> Result<(), i32> {
        *calls = 0;
        Ok(())
    }

    fn free(&self, _handle: &ModuleHandle) -> Result<(), i32> {
        Ok(())
    }

    fn trigger(&self, _handle: &ModuleHandle, cmd: i32) -> Result<(), i32> {
        // Echo the command back so the test can verify dispatch carries
        // arguments through.
        if cmd == 0 {
            Ok(())
        } else {
            Err(-cmd)
        }
    }

    fn set_config_param(
        &self,
        _handle: &ModuleHandle,
        param_id_data: u32,
    ) -> Result<(), i32> {
        // Only id == 0xCAFE is accepted; anything else is EINVAL.
        if (param_id_data >> 16) & 0x3FFF == 0xCAFE & 0x3FFF {
            self.param.store(param_id_data & 0xFFFF, Ordering::Relaxed);
            Ok(())
        } else {
            Err(err::EINVAL)
        }
    }
}

define_module!(DemoMod, rust_demo_module_interface);
