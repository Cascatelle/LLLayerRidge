"""Build an Arke shaderpack from an audited original ZIP."""
import argparse
import os
import tempfile
import zipfile
from pathlib import Path

from arke_dual_common import archive_digest
import arke_latest
import arke_native_voxy
import prepare_bliss_arke as bliss
import prepare_iterationrp_arke as iteration
import prepare_photon_arke as photon

PACKS = {
    "complementary": ("ComplementaryReimagined r5.9.3", arke_native_voxy.COMPLEMENTARY, ("voxy",), "complementary"),
    "bsl": ("BSL v10.1.1", arke_native_voxy.BSL, ("voxy",), "bsl"),
    "photon": ("Photon 1.4", "da0929b38f5fd99befaaa8cd141cbf60e1fad05b92d916d0eeeee7c79f86c0fd", ("voxy", "legacy"), "photon"),
    "bliss": ("Bliss v2.1.2 (Chocapic13 edit)", arke_latest.BLISS, ("voxy",), "bliss"),
    "iterationrp": ("iterationRP Alpha 0.8.31", arke_latest.ITERATION, ("voxy",), "iterationrp"),
    "bliss-clrwl": ("Bliss v2.1.2 + Clrwl 1.0.5", bliss.EXPECTED, ("legacy",), "bliss"),
    "iterationrp-legacy": ("iterationRP Alpha 0.8.15", iteration.SOURCE_SHA256, ("legacy",), "iterationrp"),
}


def identify(digest, requested=None):
    for name, (version, expected, modes, family) in PACKS.items():
        if digest == expected:
            if requested is not None and requested != family:
                raise ValueError(f"Original SHA-256 identifies {version}, not --pack {requested}")
            return name
    supported = ", ".join(spec[0] for spec in PACKS.values())
    raise ValueError(f"Unsupported original SHA-256 {digest}. Supported originals: {supported}")


def build(source, output, pack=None, mode=None):
    digest = archive_digest(source)
    name = identify(digest, pack)
    version, _, modes, _ = PACKS[name]
    mode = modes[0] if mode is None else mode
    if mode not in modes:
        raise ValueError(f"{version} supports --mode {' / '.join(modes)}")
    if output.exists() or source.resolve() == output.resolve():
        raise ValueError("Choose an unused output filename")
    with zipfile.ZipFile(source) as upstream:
        if upstream.testzip() is not None or len(set(upstream.namelist())) != len(upstream.infolist()):
            raise ValueError("Invalid or duplicate entries in original ZIP")

    with tempfile.TemporaryDirectory(dir=output.parent) as work:
        temp = Path(work) / "shader.zip"
        if name == "photon":
            photon.build_variant(source, temp, mode=mode)
        elif name in ("complementary", "bsl"):
            arke_native_voxy.build(source, temp, digest)
        elif name in ("iterationrp", "bliss"):
            arke_latest.build(source, temp, digest)
        elif name == "iterationrp-legacy":
            iteration.build_legacy(source, temp)
        else:
            bliss.build_legacy(source, temp)
        with zipfile.ZipFile(temp) as product:
            if product.testzip() is not None or len(set(product.namelist())) != len(product.infolist()):
                raise ValueError("Invalid or duplicate entries in generated ZIP")
        os.link(temp, output)
    return name, mode


def main(default_pack=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--pack", default=default_pack, choices=sorted({spec[3] for spec in PACKS.values()}))
    parser.add_argument("--mode", choices=("voxy", "legacy"))
    args = parser.parse_args()
    try:
        pack, mode = build(args.source, args.output, args.pack, args.mode)
    except (ValueError, OSError, zipfile.BadZipFile) as exc:
        parser.exit(1, f"{exc}\n")
    print(f"{PACKS[pack][0]} ({mode}) -> {args.output}")


if __name__ == "__main__":
    main()
