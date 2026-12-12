#!/usr/bin/env python3
# x86_64 test builds of the NVN record layer (dm/gfx/tests/Makefile.linux): what dm/gfx/nvn/nvn_thunks.S and nvn_entry.S give the arm64 host, for a test that calls the NVN
# functions from x86_64 C instead of from guest code. The game reaches each function through a trampoline that loads its slot (hle_nvn.c nvn_slot: {count, fn}, 16 bytes) and jumps
# to the slot's function, with the slot address in x16; here r11 carries it. The entries the slot table may hold besides an implementation:
#   nvn_unimpl_entry: nvn_unimpl_c(slot, first three arguments)
#   nvn_big_entry:    the arm64 host runs non-recording functions on its large stack; a test runs them on its own thread's stack (nvn_big_real[i])
#   nvn_prof_entry:   DM_NVN_PROF's timing wrapper: here straight to nvn_real[i], untimed
# The names come from nvn_thunks.S, in its order (the slot order), so the two cannot disagree.
# Usage: nvn_thunks_x86.py <dm/gfx/nvn/nvn_thunks.S> <out.s>
import re
import sys


def names(path):
    out = []
    for line in open(path, encoding='utf-8'):
        m = re.match(r'\s*Ln(\d+):\s*\.asciz\s+"([^"]*)"', line)
        if m:
            if int(m.group(1)) != len(out):
                sys.exit(f'{path}: name Ln{m.group(1)} out of order')
            out.append(m.group(2))
    if not out:
        sys.exit(f'{path}: no names (Ln<i>: .asciz "...")')
    return out


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__ or 'usage: nvn_thunks_x86.py <nvn_thunks.S> <out.s>')
    n = names(sys.argv[1])
    o = ['    .text']
    for i in range(len(n)):
        o += [f'    .p2align 4', f'nvnth_{i}:', f'    leaq nvn_slot+{16 * i}(%rip), %r11', '    lock incq (%r11)', '    jmpq *8(%r11)',
              f'    .p2align 4', f'nvnthf_{i}:', f'    leaq nvn_slot+{16 * i}(%rip), %r11', '    jmpq *8(%r11)']
    o += ['    .globl nvn_unimpl_entry', '    .p2align 4', 'nvn_unimpl_entry:',
          '    movq %rdx, %rcx', '    movq %rsi, %rdx', '    movq %rdi, %rsi', '    movq %r11, %rdi', '    jmp nvn_unimpl_c']
    for entry, table in (('nvn_big_entry', 'nvn_big_real'), ('nvn_prof_entry', 'nvn_real')):
        o += [f'    .globl {entry}', '    .p2align 4', f'{entry}:',
              '    leaq nvn_slot(%rip), %r10', '    subq %r10, %r11', '    shrq $4, %r11',
              f'    leaq {table}(%rip), %r10', '    jmpq *(%r10,%r11,8)']
    o += ['    .section .data.rel.ro,"aw"', '    .p2align 3']
    for table, label in (('nvn_thunk', 'nvnth_'), ('nvn_thunk_fast', 'nvnthf_')):
        o += [f'    .globl {table}', f'{table}:'] + [f'    .quad {label}{i}' for i in range(len(n))]
    o += ['    .globl nvn_names', 'nvn_names:'] + [f'    .quad .Lname{i}' for i in range(len(n))]
    o += ['    .section .rodata.str1.1,"aMS",@progbits,1'] + [f'.Lname{i}: .asciz "{s}"' for i, s in enumerate(n)]
    o += ['    .section .note.GNU-stack,"",@progbits', '']
    open(sys.argv[2], 'w').write('\n'.join(o))


if __name__ == '__main__':
    main()
