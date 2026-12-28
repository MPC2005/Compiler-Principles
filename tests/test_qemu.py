#!/usr/bin/env python3
"""Link generated RISC-V assembly and run it with qemu-riscv64."""
import argparse
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
RUNTIME = r'''
#include <stdio.h>
int getint(void) { int x = 0; return scanf("%d", &x) == 1 ? x : 0; }
void putint(int x) { printf("%d", x); }
void putch(int x) { putchar(x); }
'''


def run(command, data=None):
    return subprocess.run(command, input=data, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, timeout=30)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', type=pathlib.Path, default=ROOT / 'build/compiler')
    parser.add_argument('--phi-fixture', type=pathlib.Path, default=ROOT / 'build/phi_fixture')
    parser.add_argument('--cases', type=pathlib.Path,
                        help='optional course functional case directory')
    args = parser.parse_args()
    for name in ('riscv64-linux-gnu-gcc', 'qemu-riscv64'):
        if not shutil.which(name):
            parser.error('missing required tool: ' + name)
    for binary in (args.compiler, args.phi_fixture):
        if not binary.is_file():
            parser.error('missing executable: ' + str(binary))

    programs = [
        ('return', 'int main() { return 42; }', '', '', 42),
        ('signed_div', 'int main() { int x=getint(); putint(x / -7); putch(44); putint(x % -7); return 0; }', '-123456789\n', '17636684,-1', 0),
        ('inline_branch', 'int f(int x){ if(x<0)return 0-x; else return x+1; } int main(){int n=getint();putint(f(n));return 0;}', '-13\n', '13', 0),
        ('loop', '''int main() { int i = 0; int s = 0;
                    while (i < 5) { i = i + 1; s = s + i; }
                    putint(s); return s; }''', '', '15', 15),
        ('input', 'int main() { int n = getint(); putint(n * 2); return n; }',
         '17\n', '34', 17),
        ('short_circuit', '''int f() { putint(99); return 1; }
                    int main() { if (0 && f()) return 1;
                    if (1 || f()) return 7; else return 0; }''', '', '', 7),
        ('many_args', '''int f(int a,int b,int c,int d,int e,int f,int g,int h,int i,int j) {
                    return a+b+c+d+e+f+g+h+i+j; }
                    int main() { return f(1,2,3,4,5,6,7,8,9,10); }''', '', '', 55),
    ]
    if args.cases:
        files = sorted(args.cases.glob('*.c'))
        if not files:
            parser.error('no .c files in ' + str(args.cases))
        for source in files:
            programs.append((source.stem, source.read_text(encoding='utf-8'),
                             source.with_suffix('.in').read_text(),
                             source.with_suffix('.out').read_text(),
                             int(source.with_suffix('.exit').read_text().strip())))

    failed = 0
    with tempfile.TemporaryDirectory(prefix='toyc-qemu-') as directory:
        temp = pathlib.Path(directory)
        runtime = temp / 'runtime.c'
        runtime.write_text(RUNTIME, encoding='utf-8')

        def check(name, assembly, stdin, expected, exit_code):
            asm = temp / 'test.s'
            binary = temp / 'test.elf'
            asm.write_bytes(assembly)
            linked = run(['riscv64-linux-gnu-gcc', '-static', '-march=rv64gc',
                          '-mabi=lp64d', str(asm), str(runtime), '-o', str(binary)])
            if linked.returncode:
                return 'link failed: ' + linked.stderr.decode(errors='replace')
            result = run(['qemu-riscv64', str(binary)], stdin.encode())
            output = result.stdout.decode(errors='replace').replace('\r\n', '\n').strip()
            if result.returncode != (exit_code & 255) or output != expected.strip():
                return 'exit=%s output=%r; expected exit=%s output=%r' % (
                    result.returncode, output, exit_code & 255, expected.strip())
            return ''

        for name, source, stdin, expected, exit_code in programs:
            for flags in ([], ['-opt']):
                case_name = name + ('_opt' if flags else '_base')
                compiled = run([str(args.compiler.resolve()), '-asm', *flags], source.encode())
                error = ('compile failed: ' + compiled.stderr.decode(errors='replace')
                         if compiled.returncode else
                         check(case_name, compiled.stdout, stdin, expected, exit_code))
                print(('FAIL ' + case_name + ': ' + error) if error else ('PASS ' + case_name))
                failed += bool(error)
        for name, extra, expected in [('phi_critical', [], 5), ('phi_cycle', ['cycle'], 21)]:
            compiled = run([str(args.phi_fixture.resolve()), *extra])
            error = ('fixture failed: ' + compiled.stderr.decode(errors='replace')
                     if compiled.returncode else check(name, compiled.stdout, '', '', expected))
            print(('FAIL ' + name + ': ' + error) if error else ('PASS ' + name))
            failed += bool(error)
    print('Result: %d/%d passed' % (len(programs) * 2 + 2 - failed, len(programs) * 2 + 2))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
