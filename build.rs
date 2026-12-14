use std::path::PathBuf;
use std::process::Command;

fn main() {
    let out = PathBuf::from(std::env::var_os("OUT_DIR").unwrap());
    let compiler = std::env::var_os("CC").unwrap_or_else(|| "cc".into());
    let archiver = std::env::var_os("AR").unwrap_or_else(|| "ar".into());
    let optimization = std::env::var("OPT_LEVEL").unwrap_or_else(|_| "0".into());
    let mut objects = Vec::new();
    for name in ["arena", "backend", "discardable", "native"] {
        let source = format!("memory/{name}.c");
        let object = out.join(format!("{name}.o"));
        let status = Command::new(&compiler)
            .args([
                "-std=c11",
                "-D_DEFAULT_SOURCE",
                "-fPIC",
                "-fvisibility=hidden",
                "-Iinclude",
                "-Imemory",
                "-c",
            ])
            .arg(format!("-O{optimization}"))
            .arg(&source)
            .arg("-o")
            .arg(&object)
            .status()
            .expect("C compiler");
        assert!(status.success(), "failed to compile {source}");
        println!("cargo:rerun-if-changed={source}");
        objects.push(object);
    }
    let status = Command::new(archiver)
        .arg("crs")
        .arg(out.join("libcorby_memory.a"))
        .args(objects)
        .status()
        .expect("archiver");
    assert!(status.success(), "failed to archive discardable allocator");
    println!("cargo:rustc-link-search=native={}", out.display());
    println!("cargo:rustc-link-lib=static=corby_memory");
    println!("cargo:rerun-if-changed=memory/discardable.h");
    println!("cargo:rerun-if-changed=memory/arena.h");
    println!("cargo:rerun-if-changed=memory/backend.h");
    println!("cargo:rerun-if-changed=memory/gpu_abi.h");
    println!("cargo:rerun-if-changed=third_party/dlmalloc/malloc.c");
    println!("cargo:rerun-if-changed=include/corby/discardable_memory.h");
    println!("cargo:rerun-if-changed=include/corby/dispatch.h");
    println!("cargo:rerun-if-changed=include/corby/corby.h");
    println!("cargo:rerun-if-env-changed=CC");
    println!("cargo:rerun-if-env-changed=AR");

    // Cargo's default macOS install name embeds its build directory. A stable
    // loader identity is necessary for relocation and cross-plugin rendezvous.
    match std::env::var("CARGO_CFG_TARGET_OS").as_deref() {
        Ok("macos") => {
            println!("cargo:rustc-cdylib-link-arg=-Wl,-install_name,@rpath/libcorby.dylib")
        }
        Ok("linux") => {
            println!("cargo:rustc-link-lib=dl");
            println!("cargo:rustc-cdylib-link-arg=-Wl,-soname,libcorby.so");
        }
        _ => {}
    }
}
