import argparse
import hashlib
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

PROJECT = Path(__file__).resolve().parents[2]
WORKSPACE = PROJECT.parent
COMMIT = "94190508acf079c8aa330c7bd2d778fdc0ca24b9"
REFERENCE = WORKSPACE / "上游与参考/社区项目"
parser = argparse.ArgumentParser(description="Build 2RadeonNR's headless DLSSNR-AMD 0.1.1-alpha-hotfix core.")
parser.add_argument("--upstream", type=Path, default=REFERENCE / "DLSSNR-AMD-0.1.1-alpha-hotfix" / f"DLSSNR-AMD-{COMMIT}-{COMMIT}")
parser.add_argument("--vulkan-headers", type=Path, default=REFERENCE / "DLSSNR-AMD/toolchain/Vulkan-Headers")
parser.add_argument("--mingw-bin", type=Path, default=WORKSPACE / "工具链/mingw64/bin")
parser.add_argument("--out", type=Path, default=PROJECT / "out/dlssnr-core-011")
parser.add_argument("--r3", action="store_true", help="Build worker diagnostics (use a separate output folder)")
parser.add_argument("--m4", action="store_true", help="Include experimental RDNA4 SRDs (opt in with NR_M4_TILED_SRD=1)")
args = parser.parse_args()
REPO = args.upstream.resolve()
OUT = args.out.resolve()
MINGW_BIN = args.mingw_bin.resolve()
HEADERS = args.vulkan_headers.resolve()
STUBS = Path(__file__).with_name("nr_clean_ngx_stubs.cpp")
PE = REPO / "windows/src/pe"
CORE = REPO / "windows/src/core"
PATCHED = OUT / ("generated-m4" if args.m4 else "generated")

def add_m4_dispatch(generated):
    # Keep the pinned stage 2 recorder intact, including its scRGB and SDR resolve.
    # Both recorders share the fixed per-arena descriptor tables and cleanup.
    name = "nr_renodx_d3d12.cpp"
    original = (PE / name).read_text(encoding="utf8")
    start = original.index("uint32_t Stage::Impl::record(")
    end = original.index("\n}", start) + 2
    baseline = original[start:end].replace("Impl::record(", "Impl::record_stage2(", 1)
    decl = "    uint32_t record(ID3D12GraphicsCommandList* cmd, const Frame& f, const Frame::Net& net);"
    call = "    return impl_->record(cmd, f, net);"
    source = generated[name]
    if source.count(decl) != 1 or source.count(call) != 1:
        raise RuntimeError("Unexpected RenoDX recorder layout")
    source = source.replace(decl, decl + "\n" + decl.replace("record(", "record_stage2("))
    source = source.replace("uint32_t Stage::Impl::record(", baseline + "\n\nuint32_t Stage::Impl::record(")
    source = '#include "nr_path_u8.hpp"\n#include "nr_path_win.hpp"\n' + source
    generated[name] = source.replace(call, """    static const bool enabled = [] {
        char value[2] = {};
        const DWORD n = GetEnvironmentVariableA("NR_M4_TILED_SRD", value, sizeof(value));
        const bool override_set = n == 1 && (value[0] == '0' || value[0] == '1');
        const auto path = nr::u8::wide(nr::u8::ini_file(nr::pe::module_folder()));
        const bool on = override_set ? value[0] == '1' :
            GetPrivateProfileIntW(L"2RadeonNR.WorkerDirect", L"TiledSRD", 0, path.c_str()) == 1;
        nr::pe::log("[nr] m4 TiledSRD requested=%d source=%s", int(on), override_set ? "env" : "ini");
        return on;
    }();
    if (!enabled || nr::pe::d3d12_passthrough::arch() != nr::arch::GpuArch::rdna4)
        return impl_->record_stage2(cmd, f, net);
""" + call)
    # Quoted includes resolve beside the including file before -I. Keep all
    # consumers on the same NetTemporal and OuterHeapPool definitions.
    for unit in ("nr_d3d12_passthrough_net.hpp", "nr_renodx_d3d12.hpp", "nr_d3d12_il.hpp",
                 "nr_frame_reuse_d3d12.cpp", "nr_d3d12_passthrough_backend.cpp"):
        generated.setdefault(unit, (PE / unit).read_text(encoding="utf8"))


def add_build_progress_export(generated):
    name = "nr_dlssnr_model.cpp"
    source = generated[name]
    anchor = '    std::snprintf(out->reason, sizeof(out->reason), "%s", reason.c_str());\n    return 1;\n}\n'
    if source.count(anchor) != 1:
        raise RuntimeError("Unexpected TwoRadeonNrGetStatusV1 layout in nr_dlssnr_model.cpp")
    addition = '''
extern "C" __declspec(dllexport) int TwoRadeonNrGetBuildProgressV1(TwoRadeonNrBuildProgress* out) {
    if (!out || out->size != sizeof(*out)) return 0;
    std::unique_lock<std::recursive_mutex> lock(g_lock, std::try_to_lock);
    if (!lock.owns_lock()) return 0;
    *out = {};
    out->size = sizeof(*out);
    if (!g_d3d12_session) return 1;
    if (worker_direct_active) {
        const auto as = nr::pe::d3d12_passthrough::backend_net_status();
        out->building = as.building ? 1u : 0u;
        if (as.building) {
            nr::pe::Session::State bst;
            bst.stage = 4;
            bst.building_seconds = as.building_seconds;
            out->stage = 4u;
            out->seconds = as.building_seconds;
            out->progress = nr::pe::build_progress(bst, out->phase, sizeof(out->phase));
            const int net = as.building_net >= 0 ? as.building_net : as.want_net;
            if (net >= 0 && net < nr::kNetworkChoices)
                std::snprintf(out->network, sizeof(out->network), "%s", nr::network_label(net));
        }
        return 1;
    }
    const auto ss = g_d3d12_session->state();
    out->building = ss.building ? 1u : 0u;
    if (ss.building) {
        out->stage = ss.stage;
        out->pipesDone = ss.pipes_done;
        out->pipesTotal = ss.pipes_total;
        out->seconds = ss.building_seconds;
        out->progress = nr::pe::build_progress(ss, out->phase, sizeof(out->phase));
        const int net = ss.building_net >= 0 ? ss.building_net : ss.want_net;
        if (net >= 0 && net < nr::kNetworkChoices)
            std::snprintf(out->network, sizeof(out->network), "%s", nr::network_label(net));
    }
    return 1;
}
'''
    generated[name] = source.replace(anchor, anchor + addition, 1)


def add_multilayer_list_lifecycle(generated):
    # Separate per-frame list-open notification from per-layer state reset so
    # multiple NR layers recorded on one worker command list share one unsealed Recording.
    hdr_name = "nr_d3d12_direct_state.hpp"
    hdr_src = (PE / hdr_name).read_text(encoding="utf8")
    hdr_anchor = "void own_list_opened(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* alloc);\n"
    if hdr_src.count(hdr_anchor) != 1:
        raise RuntimeError(f"multilayer lifecycle header anchor mismatch in {hdr_name}")
    generated[hdr_name] = hdr_src.replace(
        hdr_anchor,
        hdr_anchor + "void reset_list_state(ID3D12GraphicsCommandList* list);\n",
        1,
    )

    ds_name = "nr_d3d12_direct_state.cpp"
    ds_src = generated[ds_name]
    ds_anchor = (
        "void own_list_opened(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* alloc) {\n"
        "    list = nr::pe::split::unwrap_d3d12_object(list);\n"
        "    alloc = nr::pe::split::unwrap_d3d12_object(alloc);\n"
        "    if (!list) return;\n"
        "    seal_list_recording(list);\n"
        "    note_list_alloc(list, alloc);\n"
        "    direct_state_of(list)->reset(nullptr);\n"
        "}\n"
    )
    if ds_src.count(ds_anchor) != 1:
        raise RuntimeError(f"multilayer lifecycle direct-state anchor mismatch in {ds_name}")
    ds_add = (
        "\nvoid reset_list_state(ID3D12GraphicsCommandList* list) {\n"
        "    list = nr::pe::split::unwrap_d3d12_object(list);\n"
        "    if (!list) return;\n"
        "    direct_state_of(list)->reset(nullptr);\n"
        "}\n"
    )
    generated[ds_name] = ds_src.replace(ds_anchor, ds_anchor + ds_add, 1)

    model_name = "nr_dlssnr_model.cpp"
    model_src = generated[model_name]
    sub_anchor = (
        'extern "C" __declspec(dllexport) void TwoRadeonNrSubmitted011(ID3D12CommandQueue* q, ID3D12GraphicsCommandList* list) {\n'
        "    if (!q || !list || list != worker_direct_list || q != worker_direct_queue) return;\n"
        "    ID3D12CommandList* lists[] = {list};\n"
        "    nr::pe::d3d12_direct::note_execution(q, 1, lists);\n"
        "}\n"
    )
    if model_src.count(sub_anchor) != 1:
        raise RuntimeError(f"multilayer lifecycle submit anchor mismatch in {model_name}")
    sub_add = (
        'extern "C" __declspec(dllexport) void TwoRadeonNrListOpened011(ID3D12GraphicsCommandList* list,\n'
        "                                                               ID3D12CommandAllocator* alloc) {\n"
        "    if (!list || list != worker_direct_list) return;\n"
        "    nr::pe::d3d12_direct::own_list_opened(list, alloc);\n"
        "}\n"
    )
    model_src = model_src.replace(sub_anchor, sub_anchor + sub_add, 1)

    eval_anchor = "        nr::pe::d3d12_direct::reset_list_state(cmd);\n"
    if eval_anchor not in model_src:
        eval_anchor_orig = "        nr::pe::d3d12_direct::own_list_opened(cmd, nullptr);\n"
        if model_src.count(eval_anchor_orig) != 1:
            raise RuntimeError(f"multilayer lifecycle eval anchor mismatch in {model_name}")
        model_src = model_src.replace(
            eval_anchor_orig,
            "        nr::pe::d3d12_direct::reset_list_state(cmd);\n",
            1,
        )

    # Wire upstream CallNetwork / CallLayer, per-layer Legacy/Fast Passes, DebugView / SkinMask, and last running net.
    scope_anchor = "    two_radeon_nr_produced_d3d12 = false;\n    worker_direct_active = false;\n"
    if model_src.count(scope_anchor) != 1:
        raise RuntimeError(f"multilayer scope anchor mismatch in {model_name}")
    scope_add = (
        "    two_radeon_nr_last_running_net = -1;\n"
        "    const nr::pe::renodx_route::CallNetwork two_radeon_call_net(\n"
        "        two_radeon_nr_layer_extra ? two_radeon_nr_layer_extra->network : -1);\n"
        "    const nr::pe::renodx_route::CallLayer two_radeon_call_layer(\n"
        "        two_radeon_nr_layer_extra ? two_radeon_nr_layer_extra->layerNumber : 0);\n"
    )
    model_src = model_src.replace(scope_anchor, scope_anchor + scope_add, 1)

    renodx_fast_anchor = "        two_radeon_nr_processing_fast(rf.settings, two_radeon_nr_processing->fast);\n"
    if model_src.count(renodx_fast_anchor) != 1:
        raise RuntimeError(f"multilayer renodx fast anchor mismatch in {model_name}")
    model_src = model_src.replace(
        renodx_fast_anchor,
        renodx_fast_anchor + "        two_radeon_nr_apply_renodx_extra(rf.settings);\n",
        1,
    )

    w2_fast_anchor = "                two_radeon_nr_processing_fast(settings, two_radeon_nr_processing->fast);\n"
    if model_src.count(w2_fast_anchor) != 1:
        raise RuntimeError(f"multilayer wilsjo2 fast anchor mismatch in {model_name}")
    model_src = model_src.replace(
        w2_fast_anchor,
        w2_fast_anchor + "                two_radeon_nr_apply_wilsjo2_extra(settings);\n",
        1,
    )

    direct_net_anchor = "                const auto ns = nr::pe::d3d12_passthrough::backend_net_status();\n"
    if model_src.count(direct_net_anchor) != 1:
        raise RuntimeError(f"multilayer direct net anchor mismatch in {model_name}")
    model_src = model_src.replace(
        direct_net_anchor,
        direct_net_anchor + "                two_radeon_nr_last_running_net = ns.running_net;\n",
        1,
    )

    bridge_net_anchor = "    two_radeon_nr_produced_d3d12 = ran;\n    const char* why = ran ? nullptr\n"
    if model_src.count(bridge_net_anchor) != 1:
        raise RuntimeError(f"multilayer bridge net anchor mismatch in {model_name}")
    model_src = model_src.replace(
        bridge_net_anchor,
        "    two_radeon_nr_last_running_net = session.state().running_net;\n" + bridge_net_anchor,
        1,
    )

    generated[model_name] = model_src


def prepare_sources():
    # Apply line-anchored diffs only to verified 94190508 sources. Never patch the reference tree.
    PATCHED.mkdir(exist_ok=True, parents=True)
    diff = Path(__file__).with_name("headless_011.patch").read_text(encoding="utf8")
    diff += Path(__file__).with_name("passthrough_011.patch").read_text(encoding="utf8")
    if args.r3:
        diff += Path(__file__).with_name("r3_011.patch").read_text(encoding="utf8")
    if args.m4:
        diff += Path(__file__).with_name("m4_011.patch").read_text(encoding="utf8")
    generated = {}
    for block in re.split(r"^file ", diff, flags=re.M)[1:]:
        spec, changes = block.split("\n", 1)
        path, digest = spec.split()
        unit, name = path.split("/")
        if unit == "stage1":
            source = generated[name]
        else:
            source = ({"core": CORE, "pe": PE, "stub": STUBS.parent}[unit] / name).read_text(encoding="utf8")
        if hashlib.sha256(source.encode()).hexdigest() != digest:
            raise RuntimeError(f"{COMMIT}: unexpected source {path}")
        lines, result, pos = source.splitlines(True), [], 0
        for line in changes.splitlines(True):
            if line.startswith("@@ "):
                start = int(re.match(r"@@ -(\d+)", line)[1]) - 1
                if start < pos:
                    raise ValueError(f"{path}: overlapping patch")
                result.extend(lines[pos:start])
                pos = start
                continue
            if line[0] in " -":
                if lines[pos] != line[1:]:
                    raise ValueError(f"{path}:{pos+1}: patch mismatch")
                pos += 1
            if line[0] in " +":
                result.append(line[1:])
        generated[name] = "".join(result + lines[pos:])
    add_build_progress_export(generated)
    add_multilayer_list_lifecycle(generated)
    if args.m4:
        add_m4_dispatch(generated)
    for name, text in generated.items():
        content = text.encode()
        dest = PATCHED / name
        if not dest.exists() or dest.read_bytes() != content:
            dest.write_bytes(content)


def run(cmd):
    result = subprocess.run([str(x) for x in cmd], env=env, text=True, encoding="utf-8",
                            errors="replace", capture_output=True)
    if result.returncode:
        raise RuntimeError(f"{' '.join(map(str, cmd))}\n{result.stdout}{result.stderr}")
    return result

if not (PE / "nr_ngx_core.cpp").is_file() or not (HEADERS / "registry/vk.xml").is_file():
    raise SystemExit("Pass the pinned hotfix checkout and Vulkan-Headers with --upstream and --vulkan-headers.")
prepare_sources()
CXX = MINGW_BIN / "g++.exe"
CC = MINGW_BIN / "gcc.exe"
OBJDUMP = MINGW_BIN / "objdump.exe"
env = os.environ.copy()
env["PATH"] = str(MINGW_BIN) + os.pathsep + env.get("PATH", "")
run([sys.executable, REPO / "windows/build/generate_device_chain.py", HEADERS, OUT / "nr_device_chain_sizes.hpp"])
arch = (REPO / "windows/build/arch/rdna4.sh").read_text(encoding="utf-8")
flags = re.search(r"NR_PRODUCT_DEFINES=\(\s*(.*?)\n\)", arch, re.S).group(1).split()
minhook = PROJECT / "third_party/minhook"
includes = [f"-I{x}" for x in (PATCHED, PROJECT / "src", Path(__file__).parent, HEADERS / "include", CORE, PE, OUT, minhook / "include")]
cxxflags = ["-std=c++17", "-O2", "-DNDEBUG", '-DNR_BUILD_STAMP="0.1.1-alpha-hotfix-2radeonnr+m9-selected-stage2"', "-DNR_INT4=1", *includes]
units = [(PATCHED / "nr_runtime.cpp", flags)]
units += [(CORE / f"{name}.cpp", []) for name in ("nr_native_plan", "nr_frame_reuse", "nr_wilsjo2")]
units += [(PE / f"{name}.cpp", []) for name in ("nr_pe_interop", "nr_vram_ledger", "nr_pe_renodx_route")]
units += [(PATCHED / f"{name}.cpp", []) for name in ("nr_pe_log", "nr_pe_config", "nr_renodx", "nr_screenshot", "nr_pe_vkdevice",
          "nr_pe_crash", "nr_pe_bridge", "nr_pe_d3d12split", "nr_pe_session", "nr_dlssnr_model", "nr_ngx_core")]
units += [(PATCHED / (name + ".cpp"), []) for name in ("nr_d3d12_passthrough", "nr_d3d12_direct_state")]
units.append(((PATCHED if args.r3 or args.m4 else PE) / "nr_d3d12_passthrough_backend.cpp", []))
if args.m4:
    cxxflags = [flag.replace("selected-stage2", "selected-stage2-m4") for flag in cxxflags]
units += [((PATCHED if args.m4 else PE) / (name + ".cpp"), []) for name in ("nr_d3d12_passthrough_net", "nr_renodx_d3d12", "nr_frame_reuse_d3d12")]
if args.r3:
    cxxflags = [flag.replace("selected-stage2", "selected-stage2-r3") for flag in cxxflags]
units.append((PATCHED / STUBS.name, []))
commands = [(OUT / f"{src.stem}.o", [CXX, *cxxflags, *extra, "-c", src]) for src, extra in units]
commands += [(OUT / f"mh_{src.stem}.o", [CC, "-O2", f"-I{minhook / 'include'}", "-c", src])
             for src in (minhook / "src" / unit for unit in
                         ("hook.c", "buffer.c", "trampoline.c", "hde/hde64.c"))]

def compile_unit(job):
    obj, argv = job
    stamp = obj.with_suffix(".cmd")
    key = hashlib.sha256("\0".join(map(str, argv)).encode("utf-8")).hexdigest()
    if (not obj.exists() or not stamp.exists() or stamp.read_text() != key or
            max(header_time, argv[-1].stat().st_mtime_ns) > obj.stat().st_mtime_ns):
        print(f"Compiling {obj.stem}", flush=True)
        run([*argv, "-o", obj])
        stamp.write_text(key)
    return obj

header_time = max(p.stat().st_mtime_ns for directory in (PATCHED, CORE, PE, PROJECT / "src")
                  for p in directory.glob("*.h*") if p.is_file())
processing_core = Path(__file__).with_name("nr_processing_core.inl")
if args.r3:
    header_time = max(header_time, Path(__file__).with_name("r3_core.hpp").stat().st_mtime_ns)
header_time = max(header_time, processing_core.stat().st_mtime_ns)
with ThreadPoolExecutor(max_workers=5) as pool:
    objs = list(pool.map(compile_unit, commands))

ldflags = ["-ld3d12", "-ldxgi", "-lole32", "-lversion", "-static", "-static-libgcc", "-static-libstdc++"]

# 2. Probe undefined vk* symbols for lazy loading
probe = subprocess.run([str(CXX), "-shared", "-o", "NUL", *map(str, objs), *ldflags],
                       env=env, capture_output=True, text=True, encoding="utf-8", errors="replace")
probe_text = (probe.stdout or "") + "\n" + (probe.stderr or "")
vk_syms = sorted(set(re.findall(r"(?:undefined reference|more undefined references) to `_*?(vk[A-Za-z0-9_]+)'", probe_text))
                 | set(re.findall(r"(?:undefined reference|more undefined references) to `nr_vk_p_(vk[A-Za-z0-9_]+)'", probe_text)))
non_vk_errors = [line for line in probe_text.splitlines()
                 if "undefined reference" in line
                 and not re.search(r"to `_*?(?:vk|nr_vk_)[A-Za-z0-9_]+'", line)]
if non_vk_errors:
    print("NON-VK UNDEFINED REFERENCES:")
    for message in non_vk_errors:
        print(message.encode(sys.stdout.encoding or "utf-8", errors="replace").decode(sys.stdout.encoding or "utf-8"))
    sys.exit(1)

print(f"Found {len(vk_syms)} lazy Vulkan symbols")

# Generate vulkan_lazy.s and vulkan_lazy.c (matching windows/build/vulkan_lazy.sh)
s_lines = ["// Generated for clean 0.1.1-alpha-hotfix dlssnr_core.dll", "    .text"]
for sym in vk_syms:
    s_lines.append(f"    .globl {sym}\n{sym}:\n    jmp *nr_vk_p_{sym}(%rip)")
s_lines.append("    .data")
for sym in vk_syms:
    s_lines.append(f"    .globl nr_vk_p_{sym}\n    .align 8\nnr_vk_p_{sym}:\n    .quad nr_vk_unresolved")
(OUT / "vulkan_lazy.s").write_text("\n".join(s_lines) + "\n", encoding="utf-8")

inst_re = re.compile(
    r"^vk(CreateInstance|DestroyInstance|EnumerateInstance.*|EnumeratePhysicalDevice.*|"
    r"GetPhysicalDevice.*|CreateDevice|EnumerateDevice.*|GetInstanceProcAddr|GetDeviceProcAddr|"
    r"Create.*SurfaceKHR|DestroySurfaceKHR|.*DebugUtils.*|.*DebugReport.*)$"
)
c_head = [
    "// Generated for clean 0.1.1-alpha-hotfix dlssnr_core.dll",
    "#include <windows.h>",
    "long nr_vk_unresolved(void) { return -3; }",
]
for sym in vk_syms:
    c_head.append(f"extern void* nr_vk_p_{sym};")
c_head.append("static const char* const nr_vk_names[] = {" + ", ".join(f'"{s}"' for s in vk_syms) + "};")
c_head.append("static void* const nr_vk_fallbacks[] = {" +
              ", ".join("(void*)nr_vk_unresolved" for _ in vk_syms) + "};")
c_head.append("static void** const nr_vk_slots[] = {" + ", ".join(f"&nr_vk_p_{s}" for s in vk_syms) + "};")
c_head.append("static const unsigned char nr_vk_device_level[] = {" +
              ", ".join("0" if inst_re.match(s) else "1" for s in vk_syms) + "};")

vulkan_lazy_sh = (REPO / "windows/build/vulkan_lazy.sh").read_text(encoding="utf-8")
c_tail = vulkan_lazy_sh.split("cat <<'C'\n", 1)[1].rsplit("\nC\n", 1)[0]
(OUT / "vulkan_lazy.c").write_text("\n".join(c_head) + "\n" + c_tail + "\n", encoding="utf-8")

run([CC, "-c", str(OUT / "vulkan_lazy.s"), "-o", str(OUT / "vulkan_lazy_s.o")])
run([CC, "-O2", "-c", str(OUT / "vulkan_lazy.c"), "-o", str(OUT / "vulkan_lazy_c.o")])

dll_out = OUT / "dlssnr_core.dll"
print("Linking dlssnr_core.dll...")
run([CXX, "-shared", "-o", str(dll_out), *objs, str(OUT / "vulkan_lazy_s.o"), str(OUT / "vulkan_lazy_c.o"), *ldflags])

p_exp = run([OBJDUMP, "-p", str(dll_out)])
for symbol in ("TwoRadeonNrBindWorker011", "TwoRadeonNrSubmitted011", "TwoRadeonNrProducedOutputV1",
               "TwoRadeonNrListOpened011", "TwoRadeonNrSetLayerExtraV1", "TwoRadeonNrGetLastLayerNetV1"):
    if symbol not in p_exp.stdout:
        raise RuntimeError(f"Missing worker export: {symbol}")
exports = sorted(set(re.findall(r"\bNVSDK_NGX_[A-Za-z0-9_]+", p_exp.stdout)))
dll_imports = re.findall(r"DLL Name:\s+(\S+)", p_exp.stdout)
print(f"SUCCESS: {dll_out} ({dll_out.stat().st_size} bytes)")
print(f"NGX exports ({len(exports)}): {', '.join(exports[:10])} ...")
print(f"DLL imports: {', '.join(dll_imports)}")
