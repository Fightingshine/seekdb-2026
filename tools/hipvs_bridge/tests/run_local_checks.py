#!/usr/bin/env python3
"""Local compiler + mocked SDK contracts. Never reports real GPU/SQL success."""
import argparse
import datetime
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[3]
TESTS = Path(__file__).resolve().parent
BASELINE = "634888d9b037153fa143d2c913ba4b25503e1d62"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--no-leak-checks", action="store_true", help="仅用于不支持 LeakSanitizer 的本地运行环境，报告会明确记录")
    args = parser.parse_args()
    if args.no_leak_checks and not args.sanitize:
        parser.error("--no-leak-checks 必须与 --sanitize 同时使用")
    child_env = os.environ.copy()
    if args.no_leak_checks:
        child_env["ASAN_OPTIONS"] = child_env.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    report = {"scope": "local_mock_contracts_not_GPU_or_SQL", "baseline": BASELINE,
              "started_at": datetime.datetime.now(datetime.timezone.utc).isoformat(),
              "steps": [], "gpu_tested": False, "seekdb_compiled": False,
              "sql_tested": False, "performance_verified": False,
              "sanitizers": "address,undefined" if args.sanitize else "none",
              "leak_sanitizer_disabled": args.no_leak_checks}
    def run(name, command, timeout=120):
        if name in {"bridge-contract-compile", "bridge-no-omp-compile",
                    "legacy-persistence-compile", "adaptor-gpu-compile"}:
            command = [*command, "-ldl"]
        log_path = out / (name + ".log")
        # Bound failing-process output too (some WSL sanitizer failures loop).
        def limit_output():
            import resource
            resource.setrlimit(resource.RLIMIT_FSIZE, (32*1024*1024, 32*1024*1024))
            resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
        with log_path.open("wb") as log:
            try:
                result = subprocess.run([str(x) for x in command], cwd=ROOT,
                    stdout=log, stderr=subprocess.STDOUT, timeout=timeout, env=child_env,
                    preexec_fn=limit_output if os.name == "posix" else None)
            except subprocess.TimeoutExpired:
                report["steps"].append({"name": name, "exit_code": None, "status": "timeout"})
                raise RuntimeError(name + " 超时")
        report["steps"].append({"name": name, "exit_code": result.returncode})
        print(("PASS" if result.returncode == 0 else "FAIL") + " " + name, flush=True)
        if result.returncode:
            print(log_path.read_text(encoding="utf-8", errors="replace")[-6000:], file=sys.stderr)
            raise RuntimeError(name)
    try:
        git = ["git"]
        gitfile = ROOT / ".git"
        # Resolve a Windows worktree's gitdir read-only; never rewrite .git files.
        if os.name != "nt" and gitfile.is_file() and ":/" in gitfile.read_text():
            gitdir = gitfile.read_text().split("gitdir:", 1)[1].strip().replace("\\", "/")
            drive, rest = gitdir.split(":/", 1)
            resolved = Path("/mnt") / drive.lower() / rest
            if not resolved.is_dir():
                raise RuntimeError("无法解析 Windows worktree 的 Git 元数据目录")
            git = ["git", "-c", "core.autocrlf=true", "--git-dir=" + str(resolved),
                   "--work-tree=" + str(ROOT)]
        run("v5-ancestry", [*git, "merge-base", "--is-ancestor", BASELINE, "HEAD"])
        # Text check avoids an NTFS-wide index refresh in WSL. Native Git's
        # diff --check remains part of the handoff audit on Windows.
        text_paths = [ROOT / "src/oblib/lib/vector/ob_vsag_adaptor.cpp",
                      ROOT / "src/oblib/lib/vector/cuvs_worker.h",
                      ROOT / "src/oblib/oblib_header_inventory.bzl"]
        text_paths += [p for p in (ROOT / "tools/hipvs_bridge").rglob("*")
                       if p.is_file() and p.suffix in {".h", ".cpp", ".c", ".sh", ".py"}]
        for path in text_paths:
            for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
                if line.rstrip(" \t") != line:
                    raise RuntimeError("行尾空格: {}:{}".format(path, number))
        report["steps"].append({"name": "source-whitespace", "exit_code": 0})
        print("PASS source-whitespace", flush=True)
        cxx = shutil.which(os.environ.get("CXX", "g++"))
        cc = shutil.which(os.environ.get("CC", "gcc"))
        if not cxx or not cc:
            raise RuntimeError("需要 gcc/g++，可在本机 WSL 中运行；本脚本不安装依赖")
        flags = ["-std=c++17", "-O1", "-g", "-pthread", "-Wall", "-Wextra"]
        if args.sanitize:
            flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
            # Standalone diagnostics only; keep ASan executables at fixed addresses.
            # This NEVER changes official seekdb/bridge build flags.
            if sys.platform.startswith("linux"):
                flags += ["-fno-pie", "-no-pie"]
        include = ["-I" + str(TESTS / "mocks/include"),
                   "-I" + str(ROOT / "src/oblib"),
                   "-I" + str(ROOT / "tools/hipvs_bridge"), "-I" + str(out)]
        bridge = ROOT / "tools/hipvs_bridge/seekdb_cuvs_bridge.c"
        run("bridge-c-compile", [cc, "-std=c11", "-pthread", "-Wall", "-Wextra", "-Werror",
                                  *include, "-c", bridge, "-o", out / "bridge-c.o"])
        run("bridge-cxx-compile", [cxx, *flags, "-Werror", *include, "-x", "c++", "-c",
                                    bridge, "-o", out / "bridge.o"])
        run("worker-compile", [cxx, *flags, *include, TESTS / "worker_contract.cpp", "-o", out / "worker"])
        run("worker-contract", [out / "worker"])
        mock = TESTS / "mocks/mock_hipvs.cpp"
        run("bridge-contract-compile", [cxx, *flags, "-Wno-misleading-indentation", *include,
                TESTS / "bridge_contract.cpp", mock, out / "bridge.o", "-o", out / "bridge_contract"])
        run("bridge-contract", [out / "bridge_contract", out])
        run("bridge-no-omp-compile", [cxx, *flags, "-Wno-misleading-indentation",
                "-DMOCK_NO_OMP", *include, TESTS / "omp_optional_contract.cpp", mock,
                out / "bridge.o", "-o", out / "bridge_no_omp"])
        run("bridge-no-omp-contract", [out / "bridge_no_omp"])
        shared_flags = [v for v in flags if v not in {"-fno-pie", "-no-pie"}]
        run("omp-runtime-fixture-compile", [cxx, *shared_flags, "-shared", "-fPIC",
                TESTS / "omp_runtime_fixture.cpp", "-Wl,-soname,libomp.so",
                "-o", out / "libomp.so"])
        run("omp-interposition-compile", [cxx, *flags, "-Wno-misleading-indentation",
                "-DMOCK_OMP_DSO_FIXTURE", "-rdynamic", *include,
                TESTS / "omp_interposition_contract.cpp", mock, out / "bridge.o",
                "-L" + str(out), "-Wl,-rpath," + str(out), "-lomp", "-ldl",
                "-o", out / "omp_interposition"])
        run("omp-interposition-contract", [out / "omp_interposition"])
        run("legacy-persistence-compile", [cxx, *flags, "-Wno-misleading-indentation", *include,
                ROOT / "tools/hipvs_bridge/test_persistence.cpp", mock, out / "bridge.o",
                "-o", out / "legacy_persistence"])
        run("legacy-persistence-write", [out / "legacy_persistence", "write", out / "legacy.cagra"])
        run("legacy-persistence-read", [out / "legacy_persistence", "read", out / "legacy.cagra"])
        # Compile the actual GPU block, not a rewritten copy of its implementation.
        source = (ROOT / "src/oblib/lib/vector/ob_vsag_adaptor.cpp").read_text(encoding="utf-8")
        start = source.index("#ifdef OB_BUILD_CUVS")
        end = source.index("}  // anonymous namespace", start) + len("}  // anonymous namespace")
        public_start = source.index("int cuvs_cagra_knn(", end)
        public_end = source.index("void mark_cuvs_index(", public_start)
        extracted = source[start:end] + "\n" + source[public_start:public_end] + "\n}}}\n"
        (out / "adaptor_gpu.inc").write_text(extracted, encoding="utf-8")
        adaptor_flags = [*flags, "-Wno-unused-function", "-Wno-unused-variable"]
        run("adaptor-gpu-compile", [cxx, *adaptor_flags, "-Wno-misleading-indentation",
                "-DOB_BUILD_CUVS", *include, TESTS / "adaptor_contract.cpp", mock,
                out / "bridge.o", "-o", out / "adaptor_gpu"])
        run("adaptor-gpu-contract", [out / "adaptor_gpu"])
        run("adaptor-cpu-compile", [cxx, *adaptor_flags, *include,
                TESTS / "adaptor_contract.cpp", "-o", out / "adaptor_cpu"])
        run("adaptor-cpu-contract", [out / "adaptor_cpu"])
        run("bridge-script-syntax", ["bash", "-n", ROOT / "tools/hipvs_bridge/build.sh"])
        run("official-build-script-syntax", ["bash", "-n", ROOT / "docs/gpu-vector-index-hipvs-cuvs/contest/build_v5.sh"])
        for script in (TESTS / "validate_gpu.py", TESTS / "run_local_checks.py"):
            compile(script.read_text(encoding="utf-8"), str(script), "exec")
        report["steps"].append({"name": "python-syntax", "exit_code": 0})
        for component in ("batch", "plan", "aux_scope"):
            command = [sys.executable, ROOT / "unittest/hipvs_bridge" / ("test_ddl_" + component + ".py"),
                       "--repo", ROOT, "--build-dir", out]
            if args.sanitize:
                command += ["--sanitizers"]
            run("ddl-" + component + "-contract", command)
        thread_command = [sys.executable, ROOT / "unittest/hipvs_bridge/test_thread_stack_growth.py",
                          "--repo", ROOT, "--build-dir", out]
        if args.sanitize:
            thread_command += ["--sanitizers"]
        run("thread-stack-growth-contract", thread_command)
        report["state"] = "passed"
    except Exception as exc:
        report["state"] = "failed"
        report["error"] = str(exc)
        print("FAIL " + str(exc), file=sys.stderr, flush=True)
    finally:
        report["finished_at"] = datetime.datetime.now(datetime.timezone.utc).isoformat()
        (out / "local-validation.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    return 0 if report["state"] == "passed" else 1

if __name__ == "__main__":
    sys.exit(main())
