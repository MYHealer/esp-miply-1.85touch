#!/usr/bin/env python3
"""COM37 serial monitor + command sender for ESP32 voice test."""
import serial, time, sys, threading, os

LOG = os.path.join(os.path.dirname(__file__), 'com37_monitor.log')

def monitor():
    s = serial.Serial('COM37', 115200, timeout=0.5)
    print(f'[monitor] COM37 open, logging to {LOG}')
    with open(LOG, 'a', encoding='utf-8') as f:
        f.write(f'\n=== monitor start {time.strftime("%H:%M:%S")} ===\n')
        f.flush()
        t0 = time.time()
        while time.time() - t0 < 120:  # 2 min window
            try:
                line = s.readline()
                if line:
                    txt = line.decode('utf-8', errors='replace').rstrip()
                    ts = time.strftime('%H:%M:%S')
                    print(f'[{ts}] {txt}')
                    f.write(f'[{ts}] {txt}\n')
                    f.flush()
            except Exception as e:
                print(f'[monitor] err: {e}')
                break
    s.close()
    print('[monitor] done')

if __name__ == '__main__':
    monitor()
