"""4 GiB pinned staging and shared-pool benchmark: modal run tools/discardable_staging_modal.py.

Uploads the local Corby source only. CUDA is used by the opt-in test targets;
the allocator/runtime keep their ordinary host-memory dependency boundary.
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
    .apt_install("cmake", "ninja-build", "g++", "curl", "ca-certificates", "numactl", "pciutils")
    .run_commands(
        "curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs -o /tmp/rustup.sh",
        "sh /tmp/rustup.sh -y --profile minimal --default-toolchain 1.85.0",
    )
    .env({"OMP_WAIT_POLICY": "PASSIVE", "PATH": "/root/.cargo/bin:/usr/local/cuda/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"})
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

app = modal.App("corby-discardable-staging", image=image)


@app.function(gpu="H100", cpu=8, memory=24576, timeout=600)
def benchmark() -> dict:
    import os
    import platform
    import threading
    import time

    def run(arguments, required=True):
        print("+ " + shlex.join(arguments), flush=True)
        lines = []
        with subprocess.Popen(arguments, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as process:
            for line in process.stdout:
                print(line, end="", flush=True)
                lines.append(line)
            code = process.wait()
        if code and required:
            raise subprocess.CalledProcessError(code, arguments)
        return "".join(lines)

    environment = {}
    for label, command in {
        "gpu": ["nvidia-smi"],
        "pci": ["nvidia-smi", "--query-gpu=name,pci.bus_id,pcie.link.gen.current,pcie.link.gen.max,pcie.link.width.current,pcie.link.width.max", "--format=csv"],
        "topology": ["nvidia-smi", "topo", "-m"],
        "numa": ["numactl", "--hardware"],
        "cuda": ["nvcc", "--version"],
        "memory": ["cat", "/proc/meminfo"],

    }.items():
        environment[label] = run(command, required=False)
    environment["platform"] = platform.platform()
    environment["requested_memory_mib"] = 24576
    environment["process_status"] = Path("/proc/self/status").read_text()
    environment["cpu_affinity"] = sorted(os.sched_getaffinity(0))
    print("AFFINITY " + str(environment["cpu_affinity"]), flush=True)
    run(["cmake", "-G", "Ninja", "-S", "/corby", "-B", "/tmp/corby-build",
         "-DCMAKE_BUILD_TYPE=Release", "-DCORBY_BUILD_RUNTIME=OFF", "-DCORBY_BUILD_CUDA_TESTS=ON"])
    run(["cmake", "--build", "/tmp/corby-build", "--target", "corby_discardable_staging_bench", "--parallel", "8"])
    samples = []
    stop = threading.Event()

    def monitor():
        try:
            while not stop.is_set():
                command = ["nvidia-smi", "--query-gpu=pcie.link.gen.current,pcie.link.gen.max,pcie.link.width.current,pcie.link.width.max", "--format=csv,noheader"]
                result = subprocess.run(command, text=True, capture_output=True)
                line = result.stdout.strip() or result.stderr.strip()
                samples.append({"time": time.monotonic(), "link": line})
                print("LINK " + line, flush=True)
                if result.returncode:
                    break
                stop.wait(0.25)
        except BaseException as error:
            samples.append({"error": str(error)})
            print("LINK_MONITOR_ERROR " + str(error), flush=True)

    thread = threading.Thread(target=monitor)
    thread.start()
    try:
        output = run(["/tmp/corby-build/corby_discardable_staging_bench"])
    finally:
        stop.set()
        thread.join()
    return {"environment": environment, "links": samples, "output": output,
            "source_hashes": json.loads(Path("/corby/source_hashes.json").read_text())}


@app.local_entrypoint()
def main():
    command = shlex.join([sys.executable, "-m", "modal", "app", "logs", app.app_id])
    if sys.platform == "darwin":
        subprocess.run(["osascript", "-e", 'tell application "Terminal" to do script ' + json.dumps(command)], check=True)
    result = benchmark.remote()
    result["app_id"] = app.app_id
    output = Path("/tmp/corby-discardable-staging-results.json")
    output.write_text(json.dumps(result, indent=2) + "\n")
    print(f"Saved benchmark to {output}", flush=True)
