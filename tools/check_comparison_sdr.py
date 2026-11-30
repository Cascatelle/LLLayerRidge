"""Check Windows SDR output before capture, or verify the resulting comparison record and PNGs."""
import argparse
import ctypes as ct
import hashlib
import json
import struct
import time
from datetime import datetime, timezone
from pathlib import Path


def outputs():
    user = ct.windll.user32
    paths, modes = ct.c_uint32(), ct.c_uint32()
    for _ in range(4):
        rc = user.GetDisplayConfigBufferSizes(2, ct.byref(paths), ct.byref(modes))
        if rc:
            raise ct.WinError(rc)
        path_data = ct.create_string_buffer(72 * paths.value)
        mode_data = ct.create_string_buffer(64 * modes.value)
        rc = user.QueryDisplayConfig(2, ct.byref(paths), path_data, ct.byref(modes), mode_data, None)
        if rc != 122:  # ERROR_INSUFFICIENT_BUFFER when the topology changes
            break
    if rc:
        raise ct.WinError(rc)
    for i in range(paths.value):
        # DISPLAYCONFIG_PATH_TARGET_INFO begins after the 20-byte source record.
        yield path_data.raw[i * 72 + 20:i * 72 + 32]


def packet(target, kind, size):
    data = ct.create_string_buffer(size)
    data[:8] = kind.to_bytes(4, 'little') + size.to_bytes(4, 'little')
    data[8:20] = target
    return data


def inspect(target):
    data = packet(target, 15, 36)  # DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2
    rc = ct.windll.user32.DisplayConfigGetDeviceInfo(data)
    if rc:
        data = packet(target, 9, 32)
        rc = ct.windll.user32.DisplayConfigGetDeviceInfo(data)
        if rc:
            raise ct.WinError(rc)
        flags = int.from_bytes(data[20:24], 'little')
        return dict(mode='AdvancedColor' if flags & 2 else 'SDR', hdrEnabled=bool(flags & 2),
                    bits=int.from_bytes(data[28:32], 'little'), modern=False)
    flags = int.from_bytes(data[20:24], 'little')
    mode = int.from_bytes(data[32:36], 'little')
    return dict(mode={0: 'SDR', 1: 'WCG', 2: 'HDR'}.get(mode, 'Unknown'),
                hdrEnabled=bool(flags & 32), bits=int.from_bytes(data[28:32], 'little'), modern=True)


def require_sdr(disable_hdr=False):
    records = []
    for target in dict.fromkeys(outputs()):
        before = inspect(target)
        after = before
        if disable_hdr:
            deadline = time.monotonic() + 3
            requested = set()
            while after['mode'] != 'SDR' or after['hdrEnabled']:
                kind = 17 if after['mode'] == 'WCG' else 16 if after['modern'] else 10
                if kind not in requested:
                    rc = ct.windll.user32.DisplayConfigSetDeviceInfo(packet(target, kind, 24))
                    if rc:
                        raise ct.WinError(rc)
                    requested.add(kind)
                if time.monotonic() >= deadline:
                    break
                time.sleep(0.1)
                after = inspect(target)
        records.append(dict(target=target.hex(), before=before, after=after))
    print(json.dumps(dict(utc=datetime.now(timezone.utc).isoformat(), displays=records)))
    if not records or any(r['after']['mode'] != 'SDR' or r['after']['hdrEnabled'] for r in records):
        raise SystemExit('SDR output could not be verified')


def verify_record(path):
    report = json.loads(path.read_text(encoding='utf-8-sig'))
    frames = report['screens']
    if not frames:
        raise ValueError('The comparison record contains no frames')
    dimensions = set()
    for key, frame in frames.items():
        displays = frame['display']['displays']
        if not displays or any(d['after']['mode'] != 'SDR' or d['after']['hdrEnabled'] is not False for d in displays):
            raise ValueError(f'{key}: SDR display state was not recorded')
        data = (path.parent / frame['file']).read_bytes()
        if hashlib.sha256(data).hexdigest() != frame['sha256'].lower():
            raise ValueError(f'{key}: original image digest does not match')
        if len(data) < 33 or data[:8] != b'\x89PNG\r\n\x1a\n' or data[12:16] != b'IHDR' or data[24] != 8:
            raise ValueError(f'{key}: expected an 8-bit PNG')
        dimensions.add(struct.unpack('>II', data[16:24]))
    if len(dimensions) != 1:
        raise ValueError(f'Comparison frames have different dimensions: {sorted(dimensions)}')
    width, height = dimensions.pop()
    print(json.dumps(dict(verifiedFrames=len(frames), width=width, height=height, mode='SDR')))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--disable-hdr', action='store_true')
    mode.add_argument('--verify-record', type=Path, metavar='JSON')
    args = parser.parse_args()
    if args.verify_record:
        try:
            verify_record(args.verify_record)
        except (OSError, ValueError, KeyError, TypeError) as error:
            parser.exit(1, f'Comparison verification failed: {error}\n')
    else:
        require_sdr(args.disable_hdr)
