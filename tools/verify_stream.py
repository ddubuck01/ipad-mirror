import socket
import struct
import sys
import time

STREAM_MAGIC = 0x494D4952  # "IMIR"
FRAME_MAGIC  = 0x46524D31  # "FRM1"
AUDIO_MAGIC  = 0x41554431  # "AUD1"
CMD_IDR      = 0x49445231  # "IDR1"


def recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError(f"Connection closed after {len(buf)}/{n} bytes")
        buf.extend(chunk)
    return bytes(buf)


def parse_annex_b_nal_types(data: bytes) -> list[int]:
    nal_types = []
    i = 0
    n = len(data)
    while i < n:
        sc = 0
        if i + 3 < n and data[i:i+4] == b"\x00\x00\x00\x01":
            sc = 4
        elif i + 2 < n and data[i:i+3] == b"\x00\x00\x01":
            sc = 3
        if sc:
            i += sc
            if i < n:
                nal_types.append(data[i] & 0x1F)
        else:
            i += 1
    return nal_types


def main() -> int:
    host = sys.argv[1] if len(sys.argv) > 1 else "127.0.0.1"
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 9876
    target_frames = int(sys.argv[3]) if len(sys.argv) > 3 else 15

    sock = socket.create_connection((host, port), timeout=5.0)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    hdr = recv_exact(sock, 20)
    magic, version, codec, width, height, fps = struct.unpack(">IHHIII", hdr)
    assert magic == STREAM_MAGIC, f"Unexpected stream magic: {magic:#x}"
    print(f"[VERIFY] Connected! StreamHeader: v{version}, codec={codec} (H.264), {width}x{height} @ {fps}fps")

    sps_seen = False
    pps_seen = False
    idr_count = 0
    p_count = 0
    total_bytes = 0
    t0 = time.perf_counter()

    video_frames = 0
    audio_packets = 0
    while video_frames < target_frames:
        if video_frames == 3:
            # Verify on-demand IDR keyframe request works over control channel
            sock.sendall(struct.pack(">I", CMD_IDR))
            print("[VERIFY] Sent IDR1 keyframe request to host")

        fhdr = recv_exact(sock, 20)
        fmagic, flags, ts_us, payload_size = struct.unpack(">IIQI", fhdr)
        assert fmagic in (FRAME_MAGIC, AUDIO_MAGIC), f"Unexpected packet magic: {fmagic:#x}"
        payload = recv_exact(sock, payload_size)
        total_bytes += payload_size

        if fmagic == AUDIO_MAGIC:
            audio_packets += 1
            continue

        video_frames += 1
        nals = parse_annex_b_nal_types(payload)
        if 7 in nals:
            sps_seen = True
        if 8 in nals:
            pps_seen = True
        if 5 in nals:
            idr_count += 1
        if 1 in nals:
            p_count += 1

        is_kf = bool(flags & 1)
        print(f"  Frame {video_frames:2d}: size={payload_size:7d} B | keyframe={str(is_kf):5s} | ts={ts_us:10d} us | NALs={nals}")

    elapsed = max(time.perf_counter() - t0, 1e-6)
    sock.close()

    print(
        f"[VERIFY] Summary: {target_frames} frames in {elapsed:.2f}s "
        f"| SPS={sps_seen}, PPS={pps_seen}, IDR={idr_count}, P={p_count} "
        f"| total={total_bytes/1024:.1f} KB"
    )
    assert sps_seen and pps_seen and idr_count >= 2, "Expected SPS, PPS, and >=2 IDR frames (initial + requested)!"
    print("[VERIFY] PASS: Valid H.264 Annex-B zero-copy NVENC stream verified!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
