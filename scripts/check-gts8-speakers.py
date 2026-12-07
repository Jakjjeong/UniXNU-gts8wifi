#!/usr/bin/env python3
"""Host tests of the speaker output (gts8-aud bit 256): the sample processing and its cap (tests/gts8_speakers_host.c), and the service, the
amplifiers and the watchdog against a simulated DSP (tests/gts8_output_host.cpp). Simulation only; no device. About two minutes."""
import subprocess
import tempfile
from pathlib import Path

PACKAGE = Path(__file__).resolve().parents[1] / 'package'
STUBS = {
    'IOKit/IOLib.h': '''#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <condition_variable>
typedef uintptr_t vm_offset_t; typedef uintptr_t vm_size_t; typedef int kern_return_t; typedef int wait_result_t; typedef struct thread *thread_t;
typedef struct IOLock IOLock;
#define THREAD_NULL ((thread_t)0)
#define KERN_SUCCESS 0
enum {kMillisecondScale = 1000000, THREAD_UNINT = 0, THREAD_AWAKENED = 0, THREAD_TIMED_OUT = 1, kIOMapAnywhere = 1, kIOMapWriteCombineCache = 2};
extern "C" {
void IOSleep(unsigned); void IODelay(unsigned); void *IOMallocData(size_t); kern_return_t kernel_thread_start(void (*)(void *, wait_result_t), void *, thread_t *);
void thread_deallocate(thread_t); thread_t current_thread(void); void clock_interval_to_deadline(uint32_t, uint32_t, uint64_t *);
uint64_t mach_absolute_time(void); void absolutetime_to_nanoseconds(uint64_t, uint64_t *); void nanoseconds_to_absolutetime(uint64_t, uint64_t *);
IOLock *IOLockAlloc(void); void IOLockLock(IOLock *); void IOLockUnlock(IOLock *); void IOLockWakeup(IOLock *, void *, bool);
int IOLockSleep(IOLock *, void *, int); int IOLockSleepDeadline(IOLock *, void *, uint64_t, int);
}
''',
    'IOKit/IOMemoryDescriptor.h': '#pragma once\n#include <stdint.h>\nstruct IOMemoryMap {uint64_t getVirtualAddress();};\n',
    'IOKit/IODeviceMemory.h': '#pragma once\n#include <IOKit/IOMemoryDescriptor.h>\nstruct IODeviceMemory {static IODeviceMemory *withRange(uint64_t, uint64_t); IOMemoryMap *map(unsigned);};\n',
    'pexpert/pexpert.h': '#pragma once\nextern "C" bool PE_parse_boot_argn(const char *, void *, int);\n',
    'kern/thread.h': '#pragma once\n', 'kern/clock.h': '#pragma once\n', 'mach/mach_time.h': '#pragma once\n',
}
with tempfile.TemporaryDirectory() as name:
    tmp = Path(name)
    for path, text in STUBS.items():
        (tmp / path).parent.mkdir(exist_ok=True)
        (tmp / path).write_text(text)
    flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-O1', '-g']
    subprocess.run(['clang', '-std=c11', '-D_GNU_SOURCE', *flags, '-fsanitize=undefined', '-fno-sanitize-recover', str(PACKAGE / 'tests/gts8_speakers_host.c'),
                    str(PACKAGE / 'Gts8SpeakerDsp.c'), '-lm', '-o', str(tmp / 'dsp')], check=True)
    subprocess.run([str(tmp / 'dsp')], check=True)
    objects = []
    for source in ('Gts8SpeakerDsp.c', 'Gts8Cs35l45.c', 'Gts8AudioReach.c', 'ShengGpr.c'):
        objects.append(str(tmp / (source + '.o')))
        subprocess.run(['clang', '-std=c11', *flags, '-c', str(PACKAGE / source), '-o', objects[-1]], check=True)
    for source in ('Gts8AudioGraph', 'Gts8SpeakerAmps'):
        # the same file without the four instructions this host does not have
        text = (PACKAGE / f'{source}.cpp').read_text().replace('"dsb sy"', '""').replace('"dc civac, %0" :: "r"(a)', '"" :: "r"(a)')
        text = text.replace('__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));', 'ctr = 4u << 16;')
        (tmp / f'{source}.cpp').write_text(text)
        objects.append(str(tmp / f'{source}.o'))
        subprocess.run(['clang++', '-std=c++17', *flags, '-Wno-unused-parameter', '-Wno-missing-field-initializers', '-I', name, '-I', str(PACKAGE), '-c',
                        str(tmp / f'{source}.cpp'), '-o', objects[-1]], check=True)
    subprocess.run(['clang++', '-std=c++17', *flags, '-Wno-unused-parameter', '-Wno-missing-field-initializers', '-I', name, '-I', str(PACKAGE), '-pthread',
                    str(PACKAGE / 'tests/gts8_output_host.cpp'), *objects, '-o', str(tmp / 'output')], check=True)
    for mode in ('play', 'late', 'pcm-stall', 'bus-hang', 'timer-dead', 'fault', 'hot', 'silent'):
        subprocess.run([str(tmp / 'output'), mode], check=True, timeout=90)
