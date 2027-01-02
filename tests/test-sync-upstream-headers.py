#!/usr/bin/env python3
"""Restaging one library reads only that library's source archive.

Builds two synthetic archives, one staged under the shared src/ directory and
one under a library subdirectory, and a download() that rejects every archive
but the library's. The unfiltered index has to trip it; the restage must not.
"""

import importlib.util
import io
import sys
import tarfile
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location(
    "sync_upstream_headers", ROOT / "scripts" / "sync-upstream-headers.py"
)
sync = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sync)

LIB_URL = "https://example.invalid/libFakeXt.tar"
SHARED_URL = "https://example.invalid/libFakeShared.tar"


def archive(directory: Path, name: str, files: dict[str, bytes]) -> Path:
    path = directory / name
    with tarfile.open(path, "w") as tar:
        for rel, payload in files.items():
            info = tarfile.TarInfo(f"{name}-1/src/{rel}")
            info.size = len(payload)
            tar.addfile(info, io.BytesIO(payload))
    return path


def main() -> int:
    with tempfile.TemporaryDirectory() as scratch:
        scratch = Path(scratch)
        archives = {
            LIB_URL: archive(scratch, "libFakeXt", {"Fake.c": b"int fake;\n"}),
            SHARED_URL: archive(scratch, "libFakeShared", {"Shared.c": b"int s;\n"}),
        }
        requested: list[str] = []

        def download(url: str, expected_sha: str) -> Path:
            requested.append(url)
            if url != LIB_URL:
                raise AssertionError(f"read an unrelated source: {url}")
            return archives[url]

        sync.download = download
        sync.SOURCES = [
            {"name": "libFakeShared", "url": SHARED_URL, "sha256": "0"},
            {
                "name": "libFakeXt",
                "url": LIB_URL,
                "sha256": "0",
                "src_take_all": True,
                "src_subdir": "src-fakext",
            },
        ]
        sync.SRC_WHITELIST = {"libFakeShared": frozenset({"Shared.c"})}

        try:
            sync.upstream_src_index()
        except AssertionError:
            pass
        else:
            print("FAIL: the unfiltered index did not read the other source")
            return 1

        staging = scratch / "staging"
        (staging / "src").mkdir(parents=True)
        sentinel = staging / "src" / "Shared.c"
        sentinel.write_bytes(b"sentinel\n")
        requested.clear()
        if sync._restage_subdir(staging, "src-fakext") != 0:
            print("FAIL: restage reported failure")
            return 1
        if requested != [LIB_URL]:
            print(f"FAIL: restage requested {requested}")
            return 1
        if (staging / "src-fakext" / "Fake.c").read_bytes() != b"int fake;\n":
            print("FAIL: the library file was not staged")
            return 1
        if sentinel.read_bytes() != b"sentinel\n":
            print("FAIL: the shared directory was touched")
            return 1
    print("test-sync-upstream-headers: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
