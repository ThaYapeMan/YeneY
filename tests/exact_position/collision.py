# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Feed the departing stream's elapsed time into the new connection report."""
import struct
import threading


class Collision:
    def __init__(self):
        self.successor_ready = threading.Event()
        self.start_count = 0
        self.successor_active = False
        self.last_elapsed = 0
        self.pending = []
        self.pending_status = []
        self.released = False
        self.injected = None
        self.lock = threading.Lock()

    def packet(self, record, packet, target):
        with self.lock:
            if record['direction'] == 'server':
                if record.get('command') == 's':
                    self.start_count += 1
                    if self.start_count == 2:
                        self.pending.append((target, packet))
                        return
                if self.pending and record['op'] == 'audg':
                    self.pending.append((target, packet))
                    return
            elif record['op'] == 'STAT':
                elapsed = struct.unpack_from('!I', packet, 8 + 43)[0]
                if not self.successor_ready.is_set():
                    self.last_elapsed = elapsed
                    if self.pending and elapsed >= 2000:
                        self.send_pending(self.pending)
                        self.successor_active = True
                    if self.successor_active and record['event'] == 'STMe':
                        self.successor_ready.set()
                elif not self.released:
                    if record['event'] == 'STMc':
                        packet = bytearray(packet)
                        self.injected = self.last_elapsed
                        struct.pack_into('!I', packet, 8 + 37, self.last_elapsed // 1000)
                        struct.pack_into('!I', packet, 8 + 43, self.last_elapsed)
                    else:
                        self.pending_status.append((target, packet))
                        return
            target.sendall(packet)

    @staticmethod
    def send_pending(pending):
        for target, packet in pending:
            target.sendall(packet)
        pending.clear()

    def release(self):
        with self.lock:
            self.released = True
            self.send_pending(self.pending_status)
