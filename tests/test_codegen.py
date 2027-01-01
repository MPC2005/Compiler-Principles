import os
import pathlib
import re
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
COMPILER = pathlib.Path(os.environ['TOYC_COMPILER'])
PHI_FIXTURE = pathlib.Path(os.environ['TOYC_PHI_FIXTURE'])
MASK = (1 << 64) - 1


def signed(value, bits=64):
    value &= (1 << bits) - 1
    return value - (1 << bits) if value & (1 << (bits - 1)) else value


def execute(assembly, inputs=()):
    instructions, labels = [], {}
    for raw in assembly.splitlines():
        line = raw.strip()
        if not line or line.startswith('.') and not line.endswith(':'):
            continue
        if line.endswith(':'):
            labels[line[:-1]] = len(instructions)
        else:
            instructions.append(line.replace(',', ' ').split())
    registers = {'sp': 1 << 20, 'ra': -1, 's0': 0}
    memory = {}
    printed = []
    inputs = iter(inputs)
    pc = labels['main']
    for _ in range(1000000):
        if pc == -1:
            return signed(registers.get('a0', 0), 32), printed
        op, *args = instructions[pc]
        pc += 1
        get = lambda r: 0 if r == 'zero' else registers.get(r, 0)
        def put(reg, value):
            if reg != 'zero': registers[reg] = signed(value)
        immediate = {'slliw':'sllw','sraiw':'sraw','srliw':'srlw','slli':'sll',
                     'srli':'srl','srai':'sra','andi':'and','ori':'or'}
        if op in immediate:
            put('imm', int(args[2]))
            args[2] = 'imm'
            op = immediate[op]
        if op == 'li': put(args[0], int(args[1]))
        elif op == 'mv': put(args[0], get(args[1]))
        elif op in ('add', 'addi', 'addiw', 'addw', 'sub', 'subw', 'mul', 'mulw', 'divw', 'remw', 'xor', 'xori', 'slt', 'and', 'sllw', 'sraw', 'srlw', 'or', 'sll', 'srl', 'sra'):
            a = get(args[1])
            b = int(args[2]) if op in ('addi', 'addiw', 'xori') else get(args[2])
            if op in ('add', 'addi', 'addiw', 'addw'): value = a + b
            elif op in ('sub', 'subw'): value = a - b
            elif op in ('mul', 'mulw'): value = a * b
            elif op in ('divw', 'remw'):
                a, b = signed(a, 32), signed(b, 32)
                quotient = abs(a) // abs(b) * (-1 if (a < 0) != (b < 0) else 1)
                value = quotient if op == 'divw' else a - quotient * b
            elif op in ('xor', 'xori'): value = a ^ b
            elif op == 'or': value = a | b
            elif op == 'srlw': value = (a & 0xffffffff) >> (b & 31)
            elif op == 'and': value = a & b
            elif op == 'sllw': value = signed(a, 32) << (b & 31)
            elif op == 'sraw': value = signed(a, 32) >> (b & 31)
            elif op == 'sll': value = a << (b & 63)
            elif op == 'srl': value = (a & MASK) >> (b & 63)
            elif op == 'sra': value = a >> (b & 63)
            else: value = int(a < b)
            put(args[0], signed(value, 32) if op.endswith('w') else value)
        elif op in ('seqz', 'snez'):
            put(args[0], int((get(args[1]) == 0) == (op == 'seqz')))
        elif op in ('lw', 'ld', 'sw', 'sd'):
            match = re.fullmatch(r'(-?\d+)\((\w+)\)', args[1])
            address = int(match[1]) + get(match[2])
            if op in ('sw', 'sd'): memory[address] = get(args[0])
            else: put(args[0], signed(memory.get(address, 0), 32 if op == 'lw' else 64))
        elif op == 'j': pc = labels[args[0]]
        elif op in ('beq','bne','blt','bge'):
            a, b = get(args[0]), get(args[1])
            if {'beq':a==b, 'bne':a!=b, 'blt':a<b, 'bge':a>=b}[op]:
                pc = labels[args[2]]
        elif op == 'bnez':
            if get(args[0]) != 0: pc = labels[args[1]]
        elif op == 'call':
            if args[0] == 'putint': printed.append(signed(get('a0'), 32))
            elif args[0] == 'putch': printed.append(chr(get('a0') & 255))
            elif args[0] == 'getint': put('a0', next(inputs))
            else:
                put('ra', pc)
                pc = labels[args[0]]
        elif op == 'ret': pc = get('ra')
        else: raise AssertionError('unsupported test instruction: ' + op)
    raise AssertionError('execution did not finish')


def compile_source(source, *flags):
    with tempfile.TemporaryDirectory() as directory:
        result = subprocess.run([str(COMPILER), '-asm', *flags], input=source,
                                capture_output=True, text=True, cwd=directory)
        if result.returncode:
            raise AssertionError(result.stderr + result.stdout)
        return result.stdout


class CodegenTest(unittest.TestCase):
    def check_program(self, source, expected, inputs=(), printed=()):
        assembly = compile_source(source)
        self.assertEqual(execute(assembly, inputs), (expected, list(printed)))
        self.assertEqual(execute(compile_source(source, '-opt'), inputs),
                         (expected, list(printed)))

    def test_comparisons_and_arithmetic(self):
        self.check_program('''int main() {
 int a = -3; int b = 2;
 return (a < b) + (a <= b) + (a > b) + (a >= b)
     + (a == b) + (a != b) + (a / b) + (a % b);
}''', 1)

    def test_nested_loop_and_short_circuit(self):
        self.check_program('''int f() { putint(99); return 1; }
int main() { int x = 0; int sum = 0;
 while (x < 4) { x = x + 1; int y = 0;
  while (y < 4) { y = y + 1; if (y == 2) continue;
    if (y == 4) break; sum = sum + x; }
 }
 if (0 && f()) sum = 100;
 if (1 || f()) sum = sum + 1;
 return sum;
}''', 21)

    def test_recursion_and_calls(self):
        self.check_program('''int fact(int n) {
 if (n <= 1) return 1; else return n * fact(n - 1);
}
void show(int x) { putint(x); }
int main() { int x = fact(5); show(x); return x; }''', 120, printed=[120])

    def test_stack_arguments_and_side_effects(self):
        self.check_program('''int ten(int a,int b,int c,int d,int e,int f,int g,int h,int i,int j) {
 return a+b+c+d+e+f+g+h+i+j;
}
int main() { return ten(1,2,3,4,5,6,7,8,9,10); }''', 55)

    def test_large_stack_frame(self):
        declarations = ''.join('int v%d = %d;' % (i, i) for i in range(280))
        self.check_program('int main() {' + declarations + ' return v279; }', 279)

    def test_phi_edge_and_parallel_copy(self):
        for args, expected in [([], 5), (['cycle'], 21)]:
            for flags in ([], ['-opt']):
                result = subprocess.run([str(PHI_FIXTURE), *args, *flags], text=True,
                                        capture_output=True, check=True)
                self.assertEqual(execute(result.stdout), (expected, []))

    def test_register_pressure_across_calls(self):
        names = ['x' + str(i) for i in range(20)]
        source = ('int main(){' + ''.join('int ' + x + '=getint();' for x in names)
                  + 'putint(7);return ' + '+'.join(names) + ';}')
        asm = compile_source(source, '-opt')
        self.assertIn('sd s11,', asm)
        self.assertIn('ld s11,', asm)
        self.assertIn('sw ', asm)
        self.assertEqual(execute(asm, range(20)), (190, [7]))

    def test_tail_call_swaps_arguments(self):
        source = """int f(int n,int a,int b){
            if(n<=0)return a;
            return f(n-1,b,a);
        }
        int main(){return f(getint(),7,19);}"""
        asm = compile_source(source, '-opt')
        self.assertEqual(asm.count('call f\n'), 1)
        self.assertEqual(execute(asm, [20001]), (19, []))

    def test_fused_branches(self):
        for op in ['==','!=','<','>','<=','>=']:
            source = ('int main(){int a=getint();int b=getint();'
                      'if(a'+op+'b)return 17;else return 9;}')
            base = compile_source(source)
            opt = compile_source(source, '-opt')
            self.assertRegex(opt, r'\b(beq|bne|blt|bge) ')
            for pair in [(-1,2),(2,-1),(0,0),(-2147483648,2147483647)]:
                self.assertEqual(execute(base, pair), execute(opt, pair))

    def test_register_arithmetic(self):
        asm = compile_source('int main(){int x=getint();return x+17;}', '-opt')
        self.assertIn('addiw ', asm)
        self.assertNotRegex(asm, r'\b(lw|sw)\b')
        self.assertNotRegex(asm, r'j (\S+)\n\1:')
        self.assertEqual(execute(asm, [2147483647]), (-2147483632, []))

    def test_loop_live_across_recursive_call(self):
        self.check_program("""int f(int x){
            if(x<2)return x;
            int y=f(x-1);
            return y+f(x-2);
        }
        int main(){int i=0;int s=0;
            while(i<8){s=s+f(i);i=i+1;}
            return s;}""", 33)

    def test_invalid_asm_has_no_stdout_or_tree_file(self):
        with tempfile.TemporaryDirectory() as directory:
            result = subprocess.run([str(COMPILER), '-asm'],
                                    input='int main() { return; }',
                                    text=True, capture_output=True, cwd=directory)
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(result.stdout, '')
            self.assertTrue(result.stderr)
            self.assertFalse((pathlib.Path(directory) / 'tree.txt').exists())

    def test_labels_are_unique_across_functions(self):
        self.check_program('''int f(int x) { if (x) return 1; else return 2; }
int g(int x) { if (x) return 3; else return 4; }
int main() { return f(0) + g(1); }''', 5)


if __name__ == '__main__': unittest.main()
