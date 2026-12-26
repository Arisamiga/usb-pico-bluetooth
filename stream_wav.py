#!/usr/bin/env python3

"""
Usage: stream_wav.py <port> <wav>
Example: stream_wav.py /dev/ttyACM0 song.wav
"""

import argparse
import os
import select
import struct
import termios
import time
import tty
import wave


class UsbConsole:
    def __init__(self, path):
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        tty.setraw(self.fd)
        attributes = termios.tcgetattr(self.fd)
        baud_rate = getattr(termios, "B2000000", termios.B921600)
        attributes[4] = baud_rate
        attributes[5] = baud_rate
        termios.tcsetattr(self.fd, termios.TCSANOW, attributes)
        self.buffer = bytearray()

    def close(self):
        os.close(self.fd)

    def readline(self, timeout):
        deadline = time.monotonic() + timeout
        while True:
            newline = self.buffer.find(b"\n")
            if newline >= 0:
                line = self.buffer[:newline]
                del self.buffer[:newline + 1]
                return line.decode("utf-8", errors="replace").strip()

            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("timed out waiting for Pico USB output")
            readable, _, _ = select.select([self.fd], [], [], remaining)
            if not readable:
                continue
            try:
                self.buffer.extend(os.read(self.fd, 4096))
            except BlockingIOError:
                continue

    def write_all(self, data):
        view = memoryview(data)
        while view:
            _, writable, _ = select.select([], [self.fd], [], 5)
            if not writable:
                raise TimeoutError("timed out writing PCM to Pico USB")
            try:
                written = os.write(self.fd, view)
            except BlockingIOError:
                continue
            view = view[written:]


def main():
    parser = argparse.ArgumentParser(description="Stream a stereo PCM WAV to Pico A2DP over USB CDC")
    parser.add_argument("port", help="Pico USB serial device, for example /dev/ttyACM0")
    parser.add_argument("wav", help="44.1 kHz, 16-bit stereo PCM WAV file")
    args = parser.parse_args()

    with wave.open(args.wav, "rb") as audio:
        if (audio.getcomptype() != "NONE" or audio.getnchannels() != 2 or
                audio.getsampwidth() != 2 or audio.getframerate() != 44100):
            raise SystemExit("WAV must be uncompressed 44.1 kHz, 16-bit stereo PCM")
        total_frames = audio.getnframes()
        if total_frames == 0 or total_frames > 0xffffffff:
            raise SystemExit("WAV frame count is empty or too large for the Pico protocol")

        console = UsbConsole(args.port)
        try:
            print("Waiting for A2DP stream; close any other serial monitor first.")
            header_sent = False
            frames_sent = 0
            last_progress = time.monotonic()
            write_window_bytes = 0
            write_window_seconds = 0.0
            write_window_chunks = 0

            while True:
                line = console.readline(180)
                fields = line.split()
                if not fields:
                    continue

                if not line.startswith("PCM_REQ ") and not line.startswith("A2DP requesting media send:"):
                    print(f"Pico: {line}")

                if fields[0] == "WAV_READY":
                    if len(fields) != 4:
                        continue
                    sample_rate, channels, bits = map(int, fields[1:])
                    if (sample_rate, channels, bits) != (44100, 2, 16):
                        raise SystemExit(
                            f"Pico expects {sample_rate} Hz, {channels} channels, {bits}-bit PCM"
                        )
                    if not header_sent:
                        console.write_all(b"PCM1" + struct.pack("<I", total_frames))
                        header_sent = True
                        print(f"Sending {total_frames} stereo frames from {args.wav}")

                elif fields[0] == "PCM_REQ" and header_sent and len(fields) == 2:
                    requested_frames = int(fields[1])
                    if requested_frames <= 0 or frames_sent + requested_frames > total_frames:
                        raise RuntimeError("Pico requested an invalid PCM chunk size")
                    pcm = audio.readframes(requested_frames)
                    if len(pcm) != requested_frames * 4:
                        raise RuntimeError("WAV ended before the advertised frame count")
                    write_started = time.monotonic()
                    console.write_all(pcm)
                    write_window_seconds += time.monotonic() - write_started
                    write_window_bytes += len(pcm)
                    write_window_chunks += 1
                    frames_sent += requested_frames
                    if write_window_chunks >= 4:
                        write_rate_kib = (
                            write_window_bytes / 1024 / write_window_seconds
                            if write_window_seconds > 0 else 0
                        )
                        print(f"USB host write rate: {write_rate_kib:.1f} KiB/s")
                        write_window_bytes = 0
                        write_window_seconds = 0.0
                        write_window_chunks = 0
                    now = time.monotonic()
                    if now - last_progress >= 2:
                        percent_tenths = frames_sent * 1000 // total_frames
                        print(f"Sent {percent_tenths // 10}.{percent_tenths % 10}% "
                              f"({frames_sent}/{total_frames} frames)")
                        last_progress = now

                elif fields[0] == "PCM_DONE":
                    print("Pico finished the WAV stream.")
                    return

                elif fields[0] in ("PCM input rejected:", "PCM playback failed:"):
                    raise RuntimeError(line)
        finally:
            console.close()


if __name__ == "__main__":
    main()