"""Record verified release archive hashes and push the three Xmake package recipes."""

import argparse
from pathlib import Path
import re
import subprocess

from package_release import DATA_ASSET, GENERATOR_ASSET, ROOT, SIDES, VERSION, digest, release_version, require


def update(repository, assets, version):
    packages = {
        "levinative": {f"{side}:{version}": f"levinative-sdk-{side}-windows-x64.zip" for side in SIDES},
        "levinativedata": {version: DATA_ASSET},
        "levinativegen": {version: GENERATOR_ASSET},
    }
    updates = {}
    for name, versions in packages.items():
        directory = repository / "packages/l" / name
        versions_file = directory / "versions.txt"
        records = {}
        original = versions_file.read_text(encoding="utf-8") if versions_file.is_file() else ""
        for number, line in enumerate(original.splitlines(), 1):
            if not line.strip():
                continue
            fields = line.split()
            valid = len(fields) == 2 and re.fullmatch(r"[a-f0-9]{64}", fields[1])
            key = fields[0]
            number_part = key.split(":", 1)[-1]
            if not valid or not VERSION.fullmatch(number_part) or key in records:
                raise ValueError(f"Invalid version entry at {versions_file}:{number}")
            records[key] = fields[1]
        for key, archive in versions.items():
            checksum = digest(require(assets / archive))
            if key in records and records[key] != checksum:
                raise ValueError(f"Refusing to replace the existing checksum for {name} {key}")
            records[key] = checksum
        updates[directory / "xmake.lua"] = require(ROOT / "templates" / f"{name}.xmake.lua").read_bytes()
        updates[versions_file] = "".join(f"{key} {value}\n" for key, value in records.items()).encode("utf-8")
    for file, content in updates.items():
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_bytes(content)
    return [str(file.relative_to(repository)) for file in updates]


def git(repository, *arguments):
    subprocess.run(["git", *arguments], cwd=repository, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repository", type=Path, required=True)
    parser.add_argument("--assets", type=Path, required=True)
    parser.add_argument("--tag", required=True)
    parser.add_argument("--commit", action="store_true")
    args = parser.parse_args()
    version = release_version(args.tag)
    repository = args.repository.resolve(strict=True)
    paths = update(repository, args.assets, version)
    if args.commit:
        git(repository, "config", "user.name", "github-actions[bot]")
        git(repository, "config", "user.email", "41898282+github-actions[bot]@users.noreply.github.com")
        git(repository, "add", "--", *paths)
        result = subprocess.run(["git", "diff", "--cached", "--quiet", "--", *paths], cwd=repository)
        if result.returncode == 1:
            git(repository, "commit", "-m", f"feat: update LeviNative packages to {version}", "--", *paths)
            # Other release repositories also push to main. Rebase this commit
            # on their updates rather than force-pushing or dropping them.
            branch = subprocess.check_output(["git", "branch", "--show-current"], cwd=repository, text=True).strip()
            for attempt in range(3):
                git(repository, "pull", "--rebase", "origin", branch)
                pushed = subprocess.run(["git", "push", "origin", f"HEAD:{branch}"], cwd=repository)
                if pushed.returncode == 0:
                    break
                if attempt == 2:
                    pushed.check_returncode()
        elif result.returncode != 0:
            result.check_returncode()
    print(f"Updated levinative, levinativedata and levinativegen to {version}")


if __name__ == "__main__":
    main()
