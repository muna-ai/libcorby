"""Linux/CUDA discardable-memory gate: modal run tools/discardable_cuda_modal.py.

Uploads the local Corby source only. CUDA is used by the opt-in test targets;
the allocator/runtime discover their GPU backing without SDK or link dependencies.
"""

from pathlib import Path
import hashlib
import json
import shlex
import shutil
import subprocess
import sys
import tempfile

import modal

ROOT = Path(__file__).resolve().parents[1]
image = (
    modal.Image.from_registry("nvidia/cuda:13.2.0-devel-ubuntu24.04", add_python="3.12")
    .apt_install("cmake", "ninja-build", "g++", "curl", "ca-certificates")
    .run_commands(
        "curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs -o /tmp/rustup.sh",
        "sh /tmp/rustup.sh -y --profile minimal --default-toolchain 1.85.0",
    )
    .env({"PATH": "/root/.cargo/bin:/usr/local/cuda/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"})
)

if modal.is_local():
    snapshot = tempfile.TemporaryDirectory(prefix="corby-cuda-")
    staged = Path(snapshot.name)
    source_hashes = {}
    sources = [ROOT / name for name in ("CMakeLists.txt", "Cargo.toml", "Cargo.lock", "build.rs")]
    for directory in ("client", "cmake", "include", "memory", "src", "tests", "third_party/dlmalloc"):
        sources.extend(path for path in (ROOT / directory).rglob("*") if path.is_file())
    for source in sources:
        if source.name != "LICENSE" and source.suffix not in (".c", ".cpp", ".h", ".hpp", ".rs", ".txt", ".cmake", ".in", ".toml", ".lock"):
            continue
        relative = source.relative_to(ROOT)
        target = staged / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
        source_hashes[str(relative)] = hashlib.sha256(source.read_bytes()).hexdigest()
    (staged / "source_hashes.json").write_text(json.dumps(source_hashes, indent=2) + "\n")
    image = image.add_local_dir(staged, remote_path="/corby")

app = modal.App("corby-discardable-cuda", image=image)


@app.function(gpu="H100:2", cpu=8, memory=8192, timeout=900)
def verify() -> dict:
    import os
    import platform

    def run(arguments: list[str], cwd: str | None = None) -> str:
        print("+ " + shlex.join(arguments), flush=True)
        lines = []
        with subprocess.Popen(arguments, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as process:
            for line in process.stdout:
                print(line, end="", flush=True)
                lines.append(line)
            code = process.wait()
        if code:
            raise subprocess.CalledProcessError(code, arguments)
        return "".join(lines)

    gpu = run(["nvidia-smi"])
    cuda = run(["nvcc", "--version"])
    compiler = run(["g++", "--version"])
    print("PLATFORM " + platform.platform(), flush=True)
    run([
        "cmake", "-G", "Ninja", "-S", "/corby", "-B", "/tmp/corby-build",
        "-DCMAKE_BUILD_TYPE=RelWithDebInfo", "-DCORBY_BUILD_RUNTIME=ON",
        "-DCORBY_BUILD_CUDA_TESTS=ON",
    ])
    run(["cmake", "--build", "/tmp/corby-build", "--parallel", "8"])
    dependencies = {}
    for artifact in ("cargo/release/libcorby.so", "corby_discardable_dynamic_standalone_test", "corby_discardable_dynamic_runtime_test"):
        needed = run(["readelf", "-d", "/tmp/corby-build/" + artifact])
        libraries = [line for line in needed.splitlines() if "NEEDED" in line]
        assert not any(name in line.lower() for line in libraries for name in ("libcuda", "libamdhip", "libhip")), libraries
        dependencies[artifact] = libraries
    tests = run(["ctest", "--test-dir", "/tmp/corby-build", "--output-on-failure", "--verbose"])
    rust = run(["cargo", "test", "--offline", "--locked"], cwd="/corby")
    result = {
        "dependencies": dependencies,
        "platform": platform.platform(),
        "gpu": gpu,
        "cuda": cuda,
        "compiler": compiler,
        "cpu_count": os.cpu_count(),
        "dma_cases": [line.strip() for line in tests.splitlines() if "DMA_PASS " in line],
        "native_tests": tests,
        "rust_tests": rust,
        "source_hashes": json.loads(Path("/corby/source_hashes.json").read_text()),
    }
    print("LINUX_CUDA_GATE_PASS", flush=True)
    return result


@app.local_entrypoint()
def main():
    # Open the complete Modal log stream in the user's Terminal as well as the
    # attached CLI. Both streams stay live during image build and execution.
    command = shlex.join([sys.executable, "-m", "modal", "app", "logs", app.app_id, "--follow"])
    if sys.platform == "darwin":
        subprocess.run([
            "osascript", "-e", 'tell application "Terminal" to do script ' + json.dumps(command)
        ], check=True)
    else:
        print(f"Live log command: {command}", flush=True)
    result = verify.remote()
    result["app_id"] = app.app_id
    output = Path(tempfile.gettempdir()) / "corby-discardable-gpu-results.json"
    output.write_text(json.dumps(result, indent=2) + "\n")
    print(f"Saved GPU qualification results to {output}", flush=True)
