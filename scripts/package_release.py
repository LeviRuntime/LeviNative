"""Assemble the two plugin/SDK pairs, data SDK and metadata generator release ZIPs."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import tomllib
import zipfile


ROOT = Path(__file__).resolve().parents[1]
SIDES = ("server", "client")
VERSION = re.compile(r"(?:0|[1-9]\d*)\.(?:0|[1-9]\d*)\.(?:0|[1-9]\d*)(?:-[0-9A-Za-z]+(?:[.-][0-9A-Za-z]+)*)?")
DATA_ASSET = "levinativedata-sdk-windows-x64.zip"
GENERATOR_ASSET = "levinativegen-windows-x64.zip"


def release_version(tag):
    if not tag.startswith("v") or not VERSION.fullmatch(tag[1:]):
        raise ValueError("Expected a release tag such as v0.1.0 or v0.1.0-rc.1")
    return tag[1:]


def digest(file):
    with file.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def require(file):
    if not file.is_file() or file.stat().st_size == 0:
        raise ValueError(f"Missing or empty release input: {file}")
    return file


def tree(directory, prefix=""):
    if not directory.is_dir():
        raise ValueError(f"Missing release directory: {directory}")
    return {prefix + file.relative_to(directory).as_posix(): file for file in sorted(directory.rglob("*")) if file.is_file()}


def write_archive(output, name, files):
    if name != name.lower():
        raise ValueError(f"Release archive must have a lowercase name: {name}")
    destination = output / name
    with zipfile.ZipFile(destination, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as archive:
        for relative, source in sorted(files.items()):
            entry = zipfile.ZipInfo(relative, date_time=(1980, 1, 1, 0, 0, 0))
            entry.compress_type = zipfile.ZIP_DEFLATED
            entry.external_attr = 0o100644 << 16
            if isinstance(source, bytes):
                archive.writestr(entry, source, compresslevel=6)
            else:
                with source.open("rb") as input_file, archive.open(entry, "w", force_zip64=True) as output_file:
                    shutil.copyfileobj(input_file, output_file)
    with zipfile.ZipFile(destination) as archive:
        damaged = archive.testzip()
        if damaged:
            raise ValueError(f"Invalid ZIP member in {name}: {damaged}")
    print(f"Packaged {name} ({len(files)} files)", flush=True)
    return digest(destination)


def assemble(inputs, output, version):
    documents = {name: require(ROOT / name) for name in ("LICENSE", "README.md", "CHANGELOG.md")}
    plans = {}
    for side in SIDES:
        source = inputs / side
        runtime = source / "LeviNative"
        manifest = json.loads(require(runtime / "manifest.json").read_text(encoding="utf-8"))
        if manifest.get("entry") != "LeviNative.dll" or manifest.get("version", "").split("+")[0] != version:
            raise ValueError(f"{side} plugin manifest does not match release {version}")
        require(runtime / "LeviNative.dll")
        require(runtime / "metadata/LeviNative.bin")
        require(runtime / "metadata/LeviNative.Dependencies.bin")
        if not list((runtime / "lib").rglob("*.lib")):
            raise ValueError(f"Missing archived static link inputs for {side}")
        plans[f"levinative-{side}-windows-x64.zip"] = documents | tree(runtime, "LeviNative/")

        service = tree(source / "LeviNative-SDK/include")
        data = tree(source / "LeviNativeData-SDK/include")
        for name in ("lr/native/services/MetadataManagerService.h", "lr/native/services/MetadataSnapshotService.h"):
            require(source / "LeviNative-SDK/include" / name)
        for name in ("Reader.h", "Metadata.h"):
            require(source / "LeviNativeData-SDK/include/lr/native_data" / name)
        library = require(source / "LeviNativeData-SDK/lib/LeviNativeData.lib")
        plans[f"levinative-sdk-{side}-windows-x64.zip"] = (
            documents
            | {"include/" + name: file for name, file in (service | data).items()}
            | tree(runtime / "metadata", "metadata/")
            | tree(runtime / "lib", "lib/")
            | {"lib/LeviNativeData.lib": library}
        )

    # These targets have no LL or target_type dependency. Compare the public
    # data contract before publishing one common SDK from the server build.
    headers = [tree(inputs / side / "LeviNativeData-SDK/include") for side in SIDES]
    if headers[0].keys() != headers[1].keys() or any(
        digest(file) != digest(headers[1][name]) for name, file in headers[0].items()
    ):
        raise ValueError("Server/client data SDK headers differ; cannot publish one common data SDK")
    plans[DATA_ASSET] = documents | tree(inputs / "server/LeviNativeData-SDK")

    generator = inputs / "server/LeviNativeGenerate"
    require(generator / "LeviNativeGenerate.exe")
    require(generator / "clang++.exe")
    require(generator / "LICENSE-LLVM.txt")
    resources = list((generator / "lib/clang").glob("*/include/stddef.h"))
    if len(resources) != 1:
        raise ValueError("Missing or ambiguous generator Clang resource headers")
    plans[GENERATOR_ASSET] = documents | tree(generator, "bin/")
    plans[GENERATOR_ASSET]["LICENSE-LLVM.txt"] = generator / "LICENSE-LLVM.txt"

    output.mkdir(parents=True, exist_ok=True)
    # Validate every input before writing any release asset.
    return {name: write_archive(output, name, files) for name, files in plans.items()}


def verify_existing(tag, output):
    release = json.loads(subprocess.check_output(
        ["gh", "release", "view", tag, "--repo", "LeviRuntime/LeviNative", "--json", "assets"], text=True
    ))
    with tempfile.TemporaryDirectory(prefix="published-", dir=output) as temporary:
        for asset in release["assets"]:
            name = asset["name"]
            local = output / name
            if not local.is_file():
                continue
            subprocess.run(["gh", "release", "download", tag, "--repo", "LeviRuntime/LeviNative",
                            "--pattern", name, "--dir", temporary], check=True)
            if digest(local) != digest(Path(temporary) / name):
                raise ValueError(f"Published asset {name} differs; refusing to replace an existing release archive")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tag", required=True)
    parser.add_argument("--inputs", type=Path, default=Path("build/release"))
    parser.add_argument("--output", type=Path, default=Path("build/dist"))
    parser.add_argument("--check-version", action="store_true")
    parser.add_argument("--verify-existing", action="store_true")
    args = parser.parse_args()
    version = release_version(args.tag)
    profile = tomllib.loads((ROOT / "lip.toml").read_text(encoding="utf-8"))
    if profile["version"] != version:
        parser.error("lip.toml version must match the release tag")
    if args.check_version:
        print(f"Release tag and lip.toml match: {version}")
        return
    assemble(args.inputs, args.output, version)
    if args.verify_existing:
        verify_existing(args.tag, args.output)


if __name__ == "__main__":
    main()
