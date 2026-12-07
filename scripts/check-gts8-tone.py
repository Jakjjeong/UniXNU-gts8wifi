#!/usr/bin/env python3
"""Host tests of the speaker test (gts8-aud bit 128): the amplifier sequence and the tone on simulated chips (tests/gts8_tone_host.c), and the
controller with its cutoff on threads (tests/gts8_amptone_host.cpp). Simulation only; no device."""
import subprocess
import tempfile
from pathlib import Path

PACKAGE = Path(__file__).resolve().parents[1] / 'package'
STUB = '''#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
typedef uintptr_t vm_offset_t; typedef uintptr_t vm_size_t; typedef int kern_return_t; typedef int wait_result_t; typedef struct thread *thread_t;
#define THREAD_NULL ((thread_t)0)
#define KERN_SUCCESS 0
enum {kMillisecondScale = 1000000};
extern "C" {
void IOSleep(unsigned); void IODelay(unsigned); kern_return_t kernel_thread_start(void (*)(void *, wait_result_t), void *, thread_t *);
void thread_deallocate(thread_t); thread_t current_thread(void); void clock_interval_to_deadline(uint32_t, uint32_t, uint64_t *);
uint64_t mach_absolute_time(void); void absolutetime_to_nanoseconds(uint64_t, uint64_t *);
}
'''
with tempfile.TemporaryDirectory() as name:
    tmp = Path(name)
    for d in ('IOKit', 'kern', 'mach'):
        (tmp / d).mkdir()
    (tmp / 'IOKit/IOLib.h').write_text(STUB)
    for h in ('kern/thread.h', 'kern/clock.h', 'mach/mach_time.h'):
        (tmp / h).write_text('#pragma once\n')
    source = (PACKAGE / 'Gts8AmpTone.cpp').read_text()
    assert source.count('"dsb sy"') == 1
    (tmp / 'Gts8AmpTone.host.cpp').write_text(source.replace('"dsb sy"', '""'))
    flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-O1', '-g']
    subprocess.run(['clang', '-std=c11', *flags, '-fsanitize=undefined', '-fno-sanitize-recover', str(PACKAGE / 'tests/gts8_tone_host.c'),
                    str(PACKAGE / 'Gts8Cs35l45.c'), '-o', str(tmp / 'tone')], check=True)
    subprocess.run([str(tmp / 'tone')], check=True)
    subprocess.run(['clang', '-std=c11', *flags, '-c', str(PACKAGE / 'Gts8Cs35l45.c'), '-o', str(tmp / 'amp.o')], check=True)
    subprocess.run(['clang++', '-std=c++17', *flags, '-Wno-unused-parameter', '-I', name, '-I', str(PACKAGE), '-pthread',
                    str(PACKAGE / 'tests/gts8_amptone_host.cpp'), str(tmp / 'amp.o'), '-o', str(tmp / 'controller')], check=True)
    for mode in ('ok', 'bus-hang', 'no-timer', 'pcm-hang', 'pcm-abort', 'fault', 'hot'):
        subprocess.run([str(tmp / 'controller'), mode], check=True)
