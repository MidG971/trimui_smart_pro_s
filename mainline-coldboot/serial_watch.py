#!/usr/bin/env python3
# Robust watcher: reopens /dev/ttyUSB0 if it vanishes, appends to log, auto-interrupts U-Boot autoboot.
import os, time, termios, tty, select, sys
LOG = '/home/dio/Downloads/trimui_smart_pro_s/serial-2026-12-28e.log'
end = time.time() + 7200
log = open(LOG, 'ab', buffering=0)
buf = b''
sent = False
while time.time() < end:
    try:
        fd = os.open('/dev/ttyUSB0', os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    except OSError:
        time.sleep(1); continue
    try:
        tty.setraw(fd)
        a = termios.tcgetattr(fd); a[4]=a[5]=termios.B115200; termios.tcsetattr(fd, termios.TCSANOW, a)
        termios.tcflush(fd, termios.TCIOFLUSH)
        while time.time() < end:
            r,_,_ = select.select([fd],[],[],0.5)
            if not r: continue
            try: c = os.read(fd, 65536)
            except BlockingIOError: continue
            except OSError: break
            if c:
                log.write(c); buf = (buf + c)[-65536:]
                if (not sent) and b'Hit any key' in buf:
                    for _ in range(6):
                        try: os.write(fd, b'x')
                        except OSError: break
                        time.sleep(0.12)
                    sent = True
                    print('INTERRUPTED autoboot', flush=True)
                if sent and b'=>' in buf[-100:]:
                    print('AT UBOOT PROMPT', flush=True)
                    # stay alive to keep logging; do not exit
    except Exception as e:
        print('err', e, flush=True)
    finally:
        try: os.close(fd)
        except OSError: pass
    time.sleep(1)
