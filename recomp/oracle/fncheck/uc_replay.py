# SPDX-License-Identifier: GPL-3.0-or-later
"""The reference half of fncheck: run one recorded function call under Unicorn (AArch64) and write the end state.

    python uc_replay.py <base.fnc> <case.fnc> <result.fnc> [--steps N] [--model a57|max]

The case's pages are laid over the base's; the function starts at the case's `fn` with the case's registers and a return
address (x30) of SENTINEL, and the run ends when it returns there. The result is an fncheck file of kind 'result':
`status` and `detail` in the header, the registers in `regs`, and every writable page as it is at the end.

Statuses (the same on both sides, oracle/fncheck/runner.cpp):
    done        returned to the sentinel
    incomplete  read or wrote a page the recording does not hold (`detail` = the address): no verdict, the recording is short
    leaves      left the recorded code: SVC, or code outside the base's code regions (another module, a host import)
    trap        undefined instruction, BRK
    timeout     more than --steps instructions
"""
import argparse
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import fncase            # noqa: E402
from fncase import PAGE, W, X   # noqa: E402

SENTINEL = 0x7ffffff000
DEFAULT_STEPS = 50_000_000
M64 = (1 << 64) - 1


def make_uc(model):
    from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
    from unicorn import arm64_const as A
    cpu = {'max': A.UC_CPU_ARM64_MAX, 'a57': A.UC_CPU_ARM64_A57}[model]
    uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM, cpu=cpu)
    uc.reg_write(A.UC_ARM64_REG_CPACR_EL1, 0x300000)         # FP / SIMD access
    return uc, A


def set_regs(uc, A, r):
    for i in range(31):
        uc.reg_write(getattr(A, 'UC_ARM64_REG_X%d' % i), r['x'][i])
    uc.reg_write(A.UC_ARM64_REG_SP, r['sp'])
    for i in range(32):
        uc.reg_write(getattr(A, 'UC_ARM64_REG_V%d' % i), int(r['v'][i], 16))
    uc.reg_write(A.UC_ARM64_REG_NZCV, (r['nzcv'] & 0xf) << 28)
    uc.reg_write(A.UC_ARM64_REG_FPCR, r['fpcr'])
    uc.reg_write(A.UC_ARM64_REG_FPSR, r['fpsr'])
    uc.reg_write(A.UC_ARM64_REG_TPIDR_EL0, r['tpidr'])
    uc.reg_write(A.UC_ARM64_REG_TPIDRRO_EL0, r['tpidrro'])


def get_regs(uc, A):
    return {'x': [uc.reg_read(getattr(A, 'UC_ARM64_REG_X%d' % i)) for i in range(31)],
            'sp': uc.reg_read(A.UC_ARM64_REG_SP),
            'v': ['%032x' % uc.reg_read(getattr(A, 'UC_ARM64_REG_V%d' % i)) for i in range(32)],
            'nzcv': (uc.reg_read(A.UC_ARM64_REG_NZCV) >> 28) & 0xf,
            'fpcr': uc.reg_read(A.UC_ARM64_REG_FPCR), 'fpsr': uc.reg_read(A.UC_ARM64_REG_FPSR),
            'tpidr': uc.reg_read(A.UC_ARM64_REG_TPIDR_EL0), 'tpidrro': uc.reg_read(A.UC_ARM64_REG_TPIDRRO_EL0)}


def replay(base, case, steps=DEFAULT_STEPS, model='max'):
    """base, case: (header, Mem) pairs. Returns (header, Mem) of the result."""
    from unicorn import (UcError, UC_HOOK_MEM_READ_UNMAPPED, UC_HOOK_MEM_WRITE_UNMAPPED, UC_HOOK_MEM_FETCH_UNMAPPED,
                         UC_HOOK_INTR, UC_HOOK_MEM_FETCH_PROT, UC_PROT_ALL, UC_PROT_READ, UC_PROT_WRITE)
    bh, bm = base
    ch, cm = case
    mem = bm.overlay(cm)
    uc, A = make_uc(model)
    for addr, data, fl in mem.runs():
        prot = UC_PROT_ALL if fl & X else (UC_PROT_READ | UC_PROT_WRITE)
        uc.mem_map(addr, len(data), prot)
        uc.mem_write(addr, data)
    if SENTINEL in mem.pages:
        raise ValueError('the sentinel page %#x is recorded memory' % SENTINEL)
    uc.mem_map(SENTINEL, PAGE)
    state = {'status': None, 'detail': ''}

    def on_unmapped(uc_, access, address, size, value, user):
        if state['status'] is None:
            state['status'], state['detail'] = 'incomplete', '%#x' % address
        return False

    def on_fetch(uc_, access, address, size, value, user):
        if state['status'] is None:
            state['status'], state['detail'] = 'leaves', 'code at %#x' % address
        return False

    def on_intr(uc_, intno, user):
        pc = uc_.reg_read(A.UC_ARM64_REG_PC)
        if state['status'] is None:
            esr_svc = intno == 2
            state['status'] = 'leaves' if esr_svc else 'trap'
            state['detail'] = ('svc' if esr_svc else 'exception %d' % intno) + ' near %#x' % pc
        uc_.emu_stop()
    uc.hook_add(UC_HOOK_MEM_READ_UNMAPPED | UC_HOOK_MEM_WRITE_UNMAPPED, on_unmapped)
    uc.hook_add(UC_HOOK_MEM_FETCH_UNMAPPED | UC_HOOK_MEM_FETCH_PROT, on_fetch)
    uc.hook_add(UC_HOOK_INTR, on_intr)
    regs = dict(ch['regs'])
    regs['x'] = list(regs['x'])
    regs['x'][30] = SENTINEL
    set_regs(uc, A, regs)
    try:
        uc.emu_start(ch['fn'], SENTINEL, count=steps)
    except UcError as e:
        if state['status'] is None:
            state['status'], state['detail'] = 'trap', str(e)
    pc = uc.reg_read(A.UC_ARM64_REG_PC)
    if state['status'] is None:
        if pc == SENTINEL:
            state['status'] = 'done'
        else:
            state['status'], state['detail'] = 'timeout', 'stopped at %#x after %d instructions' % (pc, steps)
    out = fncase.Mem()
    for a, fl in mem.flags.items():
        if fl & W:
            out.add(a, bytes(uc.mem_read(a, PAGE)), W)
    hdr = {'kind': 'result', 'side': 'unicorn', 'fn': ch['fn'], 'status': state['status'], 'detail': state['detail'],
           'regs': get_regs(uc, A)}
    return hdr, out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('base')
    ap.add_argument('case')
    ap.add_argument('result')
    ap.add_argument('--steps', type=int, default=DEFAULT_STEPS)
    ap.add_argument('--model', default='max', choices=('a57', 'max'))
    a = ap.parse_args()
    hdr, mem = replay(fncase.read(a.base), fncase.read(a.case), a.steps, a.model)
    fncase.write(a.result, hdr, mem)
    print(hdr['status'], hdr['detail'])


if __name__ == '__main__':
    main()
