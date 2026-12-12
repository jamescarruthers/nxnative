#!/usr/bin/env python3
# Linux / Android compat (dm/host/linux): the host's arm64 assembly (entry.S, dm/gfx/nvn/nvn_entry.S, nvn_thunks.S) is written for Mach-O, the one object format the Apple builds
# know. Makefile.linux preprocesses each file as clang would (-E -x assembler-with-cpp, without the C compat header), passes the result through this script and assembles what it
# prints for ELF, so those files stay byte-identical for Apple. The translation is the Mach-O to ELF spelling of the same program, nothing more:
#   - C symbols: Mach-O prefixes every C name with an underscore (_unimpl_c is C's unimpl_c); ELF does not, so one leading underscore is dropped from every identifier outside strings
#     and comments. Assembler-local labels (Mach-O L...) stay as they are: they become local symbols, which nothing outside the file sees
#   - addressing: sym@PAGE (adrp) is sym, sym@PAGEOFF (add / ldr) is :lo12:sym; the GOT forms likewise (:got: / :got_lo12:)
#   - sections: .zerofill __DATA,__bss,sym,size,align is size zero bytes at sym in .bss, aligned to 2^align; .cstring is the merged-string section; .const is .rodata
#   - Mach-O-only directives with no ELF meaning (.subsections_via_symbols, .alt_entry, .build_version) are dropped; .private_extern is .hidden
#   - a .note.GNU-stack section, so the executable keeps a non-executable stack
# Anything else Mach-O-specific (another section name, another relocation operator) stops the build with the line, rather than assembling something else.
import re
import sys

IDENT_US = re.compile(r'(?<![\w.$])_([A-Za-z_][\w$]*)')
RELOC = re.compile(r'([A-Za-z_.$][\w.$]*)@(PAGEOFF|PAGE|GOTPAGEOFF|GOTPAGE)\b')
RELOC_ELF = {'PAGE': '{}', 'PAGEOFF': ':lo12:{}', 'GOTPAGE': ':got:{}', 'GOTPAGEOFF': ':got_lo12:{}'}


def split_code(line):
    """The code part of a line and its comment (// or ;-free: arm64 Mach-O uses // and the C preprocessor removed /* */)."""
    out, q = [], False
    for i, c in enumerate(line):
        if c == '"' and (i == 0 or line[i - 1] != '\\'):
            q = not q
        if not q and line.startswith('//', i):
            return line[:i], line[i:]
        out.append(c)
    return line, ''


def rename(code):
    """Drop one leading underscore from each identifier outside string literals."""
    parts = re.split(r'("(?:[^"\\]|\\.)*")', code)
    for k in range(0, len(parts), 2):
        p = RELOC.sub(lambda m: RELOC_ELF[m.group(2)].format(m.group(1)), parts[k])
        parts[k] = IDENT_US.sub(r'\1', p)
    return ''.join(parts)


def translate(lines, name):
    out = []
    for n, raw in enumerate(lines, 1):
        line = raw.rstrip('\n')
        if line.startswith('#'):   # preprocessor line markers
            continue
        code, _comment = split_code(line)
        s = code.strip()
        word = s.split(None, 1)[0] if s else ''
        if word in ('.subsections_via_symbols', '.alt_entry', '.build_version', '.macosx_version_min', '.ios_version_min'):
            continue
        if word == '.zerofill':
            f = [x.strip() for x in s[len('.zerofill'):].split(',')]
            if len(f) < 4 or f[0] != '__DATA' or f[1] not in ('__bss', '__common'):
                sys.exit(f'{name}:{n}: macho_asm.py: unsupported .zerofill: {s}')
            sym, size, align = rename(f[2]), f[3], f[4] if len(f) > 4 else '0'
            out += ['    .pushsection .bss', f'    .balign {1 << int(align, 0)}', f'{sym}:', f'    .space {size}', '    .popsection']
            continue
        if word == '.cstring':
            out.append('    .section .rodata.str1.1,"aMS",@progbits,1')
            continue
        if word == '.const':
            out.append('    .section .rodata')
            continue
        if word == '.private_extern':
            out.append('    .hidden ' + rename(s[len(word):].strip()))
            continue
        if (word == '.section' and s[len(word):].strip().startswith('__')) or word in ('.tbss', '.tdata') or '@TLV' in s:
            sys.exit(f'{name}:{n}: macho_asm.py: no ELF spelling for this Mach-O line yet: {s}')
        out.append(rename(code))
    out.append('    .section .note.GNU-stack,"",@progbits')
    return out


def main():
    if len(sys.argv) != 3:
        sys.exit('usage: macho_asm.py <preprocessed Mach-O assembly> <ELF assembly out>')
    with open(sys.argv[1]) as f:
        lines = f.readlines()
    text = '\n'.join(translate(lines, sys.argv[1])) + '\n'
    with open(sys.argv[2], 'w') as f:
        f.write(text)


if __name__ == '__main__':
    main()
