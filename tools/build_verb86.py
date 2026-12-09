"""Build the full universal verb86 AU using locally audited 480L factory assets."""

import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import shutil
import subprocess
import tempfile


SOURCE = Path(__file__).resolve().parents[1]
REFERENCE_BUNDLE = "Lexicon480LProbe.component"
VERB86_VERSION = (1, 14, 1)


def verified_reference(reference):
    contents = reference / REFERENCE_BUNDLE / "Contents"
    info = plistlib.loads((contents / "Info.plist").read_bytes())
    executable = contents / "MacOS" / info["CFBundleExecutable"]
    audit = json.loads((reference / "builtin-au-audit.json").read_text())
    presets = json.loads((reference / "catalog.json").read_text())
    slots = [p["slot"] for p in presets]
    if (audit["passed"] != len(slots) or audit["program_count"] != len(set(slots))
            or set(audit["programs"]) != set(slots) or not audit["menu_matches"]
            or not all(p["ok"] and p["factory_pcm"] for p in audit["programs"].values())
            or hashlib.sha256(executable.read_bytes()).hexdigest() != audit["au_sha256"]):
        raise ValueError("Reference executable or catalog does not match its completed audit")
    subprocess.run(["codesign", "--verify", "--strict", contents.parent], check=True)
    return contents, info, executable


def build(reference, stage, juce, out, build_dir=None, smooth_delay_addresses=False,
          smooth_parameter_steps=False, arm64_profile=None, hsp_aot_dir=None):
    contents, info, _ = verified_reference(reference)
    destination = out / "verb86.component"
    if destination.exists():
        raise FileExistsError(f"Choose an output directory without an existing {destination.name}")
    out.mkdir(parents=True, exist_ok=True)
    build_dir = build_dir or out / "build"
    binary_dir = build_dir / "bin"
    subprocess.run(["cmake", "-S", SOURCE / "native", "-B", build_dir, "-G", "Ninja",
                    "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64",
                    "-DCMAKE_OSX_DEPLOYMENT_TARGET=12.0", "-DLEX480_EXTENDED_REVERBS=ON",
                    "-DLEX480_VERB86=ON", f"-DLEX480_JUCE_SOURCE={juce}", f"-DLEX480_STAGE={stage}",
                    f"-DLEX480_SMOOTH_DELAY_ADDRESSES={'ON' if smooth_delay_addresses else 'OFF'}",
                    f"-DLEX480_SMOOTH_PARAMETER_STEPS={'ON' if smooth_parameter_steps else 'OFF'}",
                    f"-DLEX480_ARM64_PROFILE={arm64_profile or ''}",
                    f"-DLEX480_HSP_AOT_DIR={hsp_aot_dir or ''}",
                    f"-DLEX480_GENERATED={reference}", f"-DLEX480_BINARY_DIR={binary_dir}"], check=True)
    subprocess.run(["cmake", "--build", build_dir, "--parallel", "4"], check=True)
    with tempfile.TemporaryDirectory(dir=out) as name:
        bundle = Path(name) / destination.name
        target = bundle / "Contents"
        (target / "MacOS").mkdir(parents=True)
        executable = target / "MacOS/verb86"
        shutil.copy2(binary_dir / "verb86", executable)
        if set(subprocess.check_output(["lipo", "-archs", executable], text=True).split()) != {"arm64", "x86_64"}:
            raise ValueError("Both arm64 and x86_64 slices are required")
        subprocess.run(["strip", "-S", "-x", executable], check=True)
        shutil.copytree(contents / "Resources", target / "Resources", symlinks=True)
        shutil.copy2(SOURCE / "native/Departure-Mono-OFL.txt", target / "Resources/Departure-Mono-OFL.txt")
        major, minor, patch = VERB86_VERSION
        version = f"{major}.{minor}.{patch}"
        info.update(CFBundleName="verb86", CFBundleDisplayName="verb86", CFBundleExecutable="verb86",
                    CFBundleIdentifier="com.nkstuff.verb86", CFBundleShortVersionString=version,
                    CFBundleVersion=version)
        info["AudioComponents"][0].update(name="NK Stuff: verb86", manufacturer="NkSf", subtype="Vb86",
                                         version=(major << 16) | (minor << 8) | patch)
        (target / "Info.plist").write_bytes(plistlib.dumps(info))
        subprocess.run(["codesign", "--force", "--sign", "-", bundle], check=True)
        subprocess.run(["codesign", "--verify", "--strict", bundle], check=True)
        bundle.rename(destination)
    return destination


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("reference", "stage", "juce", "out"):
        parser.add_argument("--" + key, required=True, type=Path)
    parser.add_argument("--build-dir", type=Path, help="Reuse a matching local CMake build")
    parser.add_argument("--smooth-delay-addresses", action="store_true", help="Enable smoothing for tested delay address changes in the AU")
    parser.add_argument("--smooth-parameter-steps", action="store_true", help="Enable the experimental live-edit de-clicker")
    parser.add_argument("--arm64-profile", type=Path, help="Use a measured LLVM profile for the arm64 slice")
    parser.add_argument("--hsp-aot-dir", type=Path, help="Directory with the generated hsp_kernels.inc")
    args = parser.parse_args()
    print(build(*(p.resolve() for p in (args.reference, args.stage, args.juce, args.out)),
                args.build_dir.resolve() if args.build_dir else None,
                args.smooth_delay_addresses, args.smooth_parameter_steps,
                args.arm64_profile.resolve() if args.arm64_profile else None,
                args.hsp_aot_dir.resolve() if args.hsp_aot_dir else None))
