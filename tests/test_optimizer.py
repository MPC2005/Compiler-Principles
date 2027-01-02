import os
import subprocess
import random
import tempfile
import unittest
from test_codegen import execute

COMPILER = os.environ['TOYC_COMPILER']

def compile_program(source, *options):
    with tempfile.TemporaryDirectory() as directory:
        return subprocess.run([COMPILER, *options], input=source, text=True,
                              capture_output=True, cwd=directory, check=True).stdout

class OptimizationTest(unittest.TestCase):
    def test_branch_phi_keeps_other_live_values(self):
        source = """int main(){
            int n=getint(); int a=getint(); int b=getint(); int i=0; int s=0;
            while(i<n){
                int old=a;
                if(i%2==0){ a=a+b; b=old; }
                else { b=b-a; a=old+getint(); }
                s=s+old+a-b;
                i=i+1;
            }
            putint(a);putint(b);return s;
        }"""
        base = compile_program(source, '-asm')
        opt = compile_program(source, '-asm', '-opt')
        for n in (0, 1, 2, 3, 10, 17):
            args = [n, 7, -9] + list(range(n//2))
            self.assertEqual(execute(opt, args), execute(base, args))

    def test_remainder_reused_across_both_arms_and_join(self):
        source = """int main(){
            int a=getint();int b=getint();int x;
            if(a>0)x=(a*b+19)%10007+1;
            else x=(b*a+19)%10007-1;
            return x+(a*b+19)%10007;
        }"""
        ir = compile_program(source, '-ir', '-opt')
        self.assertEqual(ir.count(', 10007\n'), 1)
        base = compile_program(source, '-asm')
        opt = compile_program(source, '-asm', '-opt')
        for args in [(317,19), (-317,19), (0,42), (2147483647,-2)]:
            self.assertEqual(execute(opt, args), execute(base, args))

    def test_invariant_remainder_and_guarded_divisor(self):
        source = """int main(){
            int n=getint();int a=getint();int i=0;int s=0;
            while(i<n){s=s+(a%10007)*i;i=i+1;}
            if(a!=0 && n%a==0)s=s+1;
            return s;
        }"""
        ir = compile_program(source, '-ir', '-opt')
        self.assertIn(', 10007\n', ir.split('br label')[0])
        self.assertIn('srem i32', ir)
        base = compile_program(source, '-asm')
        opt = compile_program(source, '-asm', '-opt')
        for args in [(0,0), (8,0), (21,-7), (35,317)]:
            self.assertEqual(execute(opt, args), execute(base, args))

    def test_odd_divisibility_and_signed_remainder(self):
        rng = random.Random(97)
        for d in (3, 5, 7, 31, 10007, 65537, 2147483647):
            limit = (2147483647 // d)*d
            inputs = [0, 1, -1, d, -d, limit, -limit, limit-1, 1-limit,
                      -2147483648, 2147483647]
            inputs += [rng.randint(-2147483648, 2147483647) for _ in range(60)]
            for body in ('if(r==0)return 1;return 0;', 'if(r!=0)return 1;return 0;',
                         'if(r==0)return 1;return r;'):
                source = 'int main(){int x=getint();int r=x%' + str(d) + ';' + body + '}'
                base = compile_program(source, '-asm')
                opt = compile_program(source, '-asm', '-opt')
                for x in inputs:
                    with self.subTest(d=d, x=x, body=body):
                        self.assertEqual(execute(opt, (x,)), execute(base, (x,)))

    def test_fixed_tail_count_and_phi_chain(self):
        for n in (4, 7, 8, 24):
            source = """int f(int n,int a,int b){
                if(n<=0)return a;
                return f(n-1,b,(a+3*b+n)%10007);
            }
            int main(){return f(N,getint(),19);}""".replace('N',str(n))
            base = compile_program(source, '-asm')
            opt = compile_program(source, '-asm', '-opt')
            for x in (0, 703, -19, 2147483647):
                self.assertEqual(execute(opt, (x,)), execute(base, (x,)))

    def test_constants_and_local_promotion(self):
        source = 'int main() { int x = 2 + 3; int y = x * 4; return y; }'
        original = compile_program(source, '-ir')
        optimized = compile_program(source, '-ir', '-opt')
        self.assertIn('alloca i32', original)
        self.assertNotIn('alloca i32', optimized)
        self.assertIn('ret i32 20', optimized)
        self.assertEqual(execute(compile_program(source, '-asm', '-opt'))[0], 20)

    def test_control_flow_and_side_effects(self):
        programs = [
            'int main() { int x = getint(); if (x) x = x + 2; else x = x - 2; putint(x); return x; }',
            'int main() { int x = 0; while (x < 5) x = x + 1; return x; }',
            'int main() { if (0) putint(42); else putint(7); return 3; }',
            'int main() { int x = getint(); return (x + 1) * (x + 1); }',
            'int main() { int x = 2147483647; return x + 1; }',
        ]
        for source in programs:
            for inputs in [(0,), (3,)]:
                with self.subTest(source=source, inputs=inputs):
                    old = execute(compile_program(source, '-asm'), inputs)
                    new = execute(compile_program(source, '-asm', '-opt'), inputs)
                    self.assertEqual(old, new)

    def test_never_fold_division_by_zero_or_overflow(self):
        for expression in ['1 / 0', '(-2147483647 - 1) / -1']:
            source = 'int main() { return ' + expression + '; }'
            self.assertIn('sdiv', compile_program(source, '-ir', '-opt'))

    def test_mem2reg_branch_and_loop_phi(self):
        programs = [
            ('int main() { int x = 0; if (getint()) x = 7; else x = 9; return x; }', [(0,), (1,)]),
            ('int main() { int n = getint(); int x = 1; int i = 1; while (i <= n) { x = x * i; i = i + 1; } return x; }', [(0,), (1,), (5,)]),
            ('int main() { int x = 1; int y = 2; int i = 0; while (i < 3) { int t = x; x = y; y = t; i = i + 1; } return x * 10 + y; }', [()]),
            ('int f(int a) { if (a) a = a + 1; else a = a - 1; return a; } int main() { return f(getint()); }', [(0,), (10,)]),
        ]
        for source, inputs_list in programs:
            optimized = compile_program(source, '-ir', '-opt')
            self.assertIn('phi i32', optimized)
            self.assertNotIn('alloca i32', optimized)
            for inputs in inputs_list:
                with self.subTest(source=source, inputs=inputs):
                    self.assertEqual(execute(compile_program(source, '-asm'), inputs),
                                     execute(compile_program(source, '-asm', '-opt'), inputs))

    def test_uninitialized_path_is_not_replaced_with_zero(self):
        source = 'int main() { int x; if (getint()) x = 4; return x; }'
        optimized = compile_program(source, '-ir', '-opt')
        self.assertIn('alloca i32', optimized)
        self.assertIn('load i32', optimized)

    def test_constant_division_and_remainder(self):
        rng = random.Random(2718)
        values = [-2147483648, -2147483647, -123456789, -17, -1, 0, 1, 17, 123456789, 2147483647]
        values += [rng.randint(-2147483648, 2147483647) for _ in range(100)]
        for divisor in (2, 3, 7, 8, 10, 31, 127, 65537, 2147483647, -2, -3, -7, -2147483648):
            for op in ('/', '%'):
                literal = '(-2147483647 - 1)' if divisor == -2147483648 else str(divisor)
                source = 'int main() { int x = getint(); return x ' + op + ' ' + literal + '; }'
                ir = compile_program(source, '-ir', '-opt')
                self.assertNotIn('sdiv i32', ir)
                self.assertNotIn('srem i32', ir)
                base = compile_program(source, '-asm')
                optimized = compile_program(source, '-asm', '-opt')
                for x in values:
                    with self.subTest(divisor=divisor, op=op, x=x):
                        self.assertEqual(execute(base, (x,)), execute(optimized, (x,)))

    def test_inlining_preserves_side_effect_order(self):
        source = 'int f(int x) { putint(x); return x+1; } int main() { int y=f(getint()); putint(y); return y; }'
        ir = compile_program(source, '-ir', '-opt')
        self.assertNotIn('call i32 @f', ir)
        for x in (-7, 0, 8):
            self.assertEqual(execute(compile_program(source, '-asm'), (x,)),
                             execute(compile_program(source, '-asm', '-opt'), (x,)))

    def test_inline_branches_and_loop_phi_edges(self):
        source = '''int choose(int x) { if (x < 0) return 0-x; else return x+1; }
int main() { int n=getint(); int i=0; int s=0;
while(i<4) { if (i<n) s=s+choose(i-n); else s=s+choose(i); i=i+1; } return s; }'''
        ir = compile_program(source, '-ir', '-opt')
        self.assertNotIn('call i32 @choose', ir)
        base = compile_program(source, '-asm')
        optimized = compile_program(source, '-asm', '-opt')
        for value in (-3, 0, 1, 3, 8):
            self.assertEqual(execute(base, (value,)), execute(optimized, (value,)))

    def test_recursive_function_is_not_inlined(self):
        source = 'int f(int x){if(x<2)return 1; else return x*f(x-1);} int main(){return f(5);}'
        ir = compile_program(source, '-ir', '-opt')
        self.assertIn('call i32 @f', ir)
        self.assertEqual(execute(compile_program(source, '-asm', '-opt'))[0], 120)

    def test_nested_inlining_and_swapped_arguments(self):
        source = 'int f(int a,int b){return a*10+b;} int g(int a,int b){return f(b,a);} int main(){return g(1,2);}'
        self.assertEqual(execute(compile_program(source, '-asm', '-opt'))[0], 21)

    def test_cse_only_reuses_dominating_expression(self):
        source = '''int main(){int x=getint(); int a=x+7; int y=0;
if(x) y=(x+7)*2; else y=(x+7)*3; return a+y;}'''
        ir = compile_program(source, '-ir', '-opt')
        self.assertEqual(ir.count('add i32 %t1, 7'), 1)
        for value in (-1, 0, 4):
            self.assertEqual(execute(compile_program(source, '-asm'), (value,)),
                             execute(compile_program(source, '-asm', '-opt'), (value,)))

    def test_commuted_expression_and_left_constant_multiplication(self):
        source = "int main(){int x=getint(); int y=getint(); return (x+y)+(y+x)+8*x;}"
        ir = compile_program(source, '-ir', '-opt')
        self.assertEqual(ir.count('add i32 %t1, %t3') + ir.count('add i32 %t3, %t1'), 1)
        self.assertIn('shl i32 %t1, 3', ir)
        base = compile_program(source, '-asm')
        optimized = compile_program(source, '-asm', '-opt')
        for values in [(-7, 4), (0, 0), (2147483647, 1)]:
            self.assertEqual(execute(base, values), execute(optimized, values))

    def test_commuted_cse_across_dominated_branch(self):
        source = "int main(){int x=getint(); int y=getint(); int a=x+y; if(x) return a+(y+x); return a+(x-y)+(y-x);}"
        ir = compile_program(source, '-ir', '-opt')
        self.assertEqual(ir.count('add i32 %t1, %t3') + ir.count('add i32 %t3, %t1'), 1)
        base = compile_program(source, '-asm')
        optimized = compile_program(source, '-asm', '-opt')
        for values in [(0, 9), (-3, 4), (8, -12)]:
            self.assertEqual(execute(base, values), execute(optimized, values))

    def test_algebraic_identities_preserve_effects(self):
        source = "int main(){int x=getint(); putint(x-x); return (x==x)+(x!=x);}"
        ir = compile_program(source, '-ir', '-opt')
        self.assertIn('call void @putint(i32 0)', ir)
        self.assertIn('ret i32 1', ir)
        for x in (-2147483648, 0, 2147483647):
            self.assertEqual(execute(compile_program(source, '-asm'), (x,)),
                             execute(compile_program(source, '-asm', '-opt'), (x,)))

    def test_block_merge_and_successor_phi(self):
        source = "int main(){int x=getint(); if(x){if(1) x=x+1; else x=x+9;} else x=x-1; return x;}"
        optimized = compile_program(source, '-ir', '-opt')
        self.assertNotIn('if.else3:', optimized)
        for x in (-3, 0, 2):
            self.assertEqual(execute(compile_program(source, '-asm'), (x,)),
                             execute(compile_program(source, '-asm', '-opt'), (x,)))
        straight = compile_program('int main(){int x=getint(); if(1) x=x+1; else x=x+9; return x;}', '-ir', '-opt')
        self.assertNotIn('br label', straight)

    def test_multiply_by_signed_high_bit(self):
        source = "int main(){int x=getint(); return x*(-2147483647-1);}"
        optimized = compile_program(source, '-ir', '-opt')
        self.assertIn('shl i32', optimized)
        base = compile_program(source, '-asm')
        asm = compile_program(source, '-asm', '-opt')
        for x in (-2147483648, -1, 0, 1, 2, 2147483647):
            self.assertEqual(execute(base, (x,)), execute(asm, (x,)))

    def test_jump_bypass_and_bitwise_identities_on_ir(self):
        ir = subprocess.run([os.environ['TOYC_OPTIMIZER_FIXTURE']], text=True,
                            capture_output=True, check=True).stdout
        self.assertNotIn('mid:', ir)
        self.assertIn('call void @putint(i32 0)', ir)
        self.assertIn('ret i32 -1', ir)
        self.assertNotIn('xor i32', ir)
        self.assertNotIn('and i32', ir)
        self.assertNotIn('or i32', ir)

    def test_strength_reduction_for_three_and_seven(self):
        for expression in ('x*3', '3*x', 'x*7', '7*x'):
            source = 'int main(){int x=getint(); return ' + expression + ';}'
            ir = compile_program(source, '-ir', '-opt')
            self.assertIn('shl i32', ir)
            self.assertNotIn('mul i32', ir)
            baseline = compile_program(source, '-asm')
            optimized = compile_program(source, '-asm', '-opt')
            for value in (-2147483648, -17, -1, 0, 1, 17, 2147483647):
                self.assertEqual(execute(baseline, (value,)), execute(optimized, (value,)))

    def test_strength_reduction_short_addition_chains(self):
        for factor in (5, 9, 10, 15):
            source = f'int main(){{int x=getint(); return x*{factor};}}'
            ir = compile_program(source, '-ir', '-opt')
            self.assertNotIn('mul i32', ir)
            baseline = compile_program(source, '-asm')
            optimized = compile_program(source, '-asm', '-opt')
            for value in (-2147483648, -12345, -1, 0, 1, 12345, 2147483647):
                self.assertEqual(execute(baseline, (value,)), execute(optimized, (value,)))

    def test_single_incoming_phi_merge_updates_successor_edge(self):
        ir = subprocess.run([os.environ['TOYC_OPTIMIZER_FIXTURE'], 'phi'], text=True,
                            capture_output=True, check=True).stdout
        self.assertNotIn('single:', ir)
        self.assertNotIn('%single ]', ir)
        self.assertIn('phi i32', ir)
        self.assertIn('%left ]', ir)
        self.assertIn('%right ]', ir)

    def test_tail_helper_in_outer_loop(self):
        source = """int f(int n,int a,int b){
            if(n<=0)return a;
            return f(n-1,(a*3+b)%10007,b);
        }
        int main(){int n=getint();int x=getint();int b=getint();int i=0;
            while(i<n){x=f(24,x,b);i=i+1;}
            return x;
        }"""
        base = compile_program(source, '-asm')
        opt = compile_program(source, '-asm', '-opt')
        self.assertNotIn('call f', opt)
        for inputs in [(0,9,5),(1,17,19),(17,703,19),(5,-22,3)]:
            self.assertEqual(execute(opt,inputs),execute(base,inputs))

    def test_grouped_affine_tail_recurrence(self):
        source = """int f(int n,int x,int b){
            if(n<=0)return x;
            return f(n-1,(x*3+b)%10007,b);
        }
        int main(){int n=getint();int x=getint();int b=getint();
            putint(f(n,x,b));return 0;}"""
        base = compile_program(source, '-asm')
        opt = compile_program(source, '-asm', '-opt')
        self.assertIn(', 81', compile_program(source, '-ir', '-opt'))
        for n in (-1, 0, 1, 3, 4, 5, 8, 19, 24):
            for x,b in [(703,19), (65535,65535), (65536,1), (-1,3),
                        (7,-5), (2147483647,3), (1,-2147483648)]:
                with self.subTest(n=n, x=x, b=b):
                    args = (n,x,b)
                    self.assertEqual(execute(opt, args), execute(base, args))

    def test_countdown_tail_loop_batches(self):
        for stop in ('n<=0', 'n==0'):
            source = """int f(int n,int a,int b){
                if(STOP)return a;
                return f(n-1,b,(a+3*b+n)%10007);
            }
            int main(){return f(getint(),703,19);}""".replace('STOP',stop)
            base = compile_program(source, '-asm')
            opt = compile_program(source, '-asm', '-opt')
            self.assertIn('icmp sgt i32', compile_program(source, '-ir', '-opt'))
            for n in range(-2 if stop == 'n<=0' else 0, 23):
                self.assertEqual(execute(opt, (n,)), execute(base, (n,)))

    def test_multiple_derived_indices(self):
        for start, condition in [(0,'i<32'), (0,'i<35'), (1,'i<=32'), (1,'i<=33')]:
            source = """int main(){
                int a=getint(); int b=getint(); int i=START; int s=0;
                while(COND){
                    s=(s+(i*3+a)+(b+i*5)+(i*7)+i*10)%1000003;
                    i=i+1;
                }
                putint(i);return s;
            }""".replace('START', str(start)).replace('COND', condition)
            base = compile_program(source, '-asm')
            opt = compile_program(source, '-asm', '-opt')
            for args in [(317,37), (-123,17), (2147483647,-31)]:
                self.assertEqual(execute(opt, args), execute(base, args))

    def test_remainder_fast_path_and_fallback(self):
        for bound in (32,35):
            source = """int main(){
                int step=getint(); int base=getint(); int i=0; int s=0;
                while(i<BOUND){s=s+(i*step+base)%1024; i=i+1;}
                putint(i);return s;
            }""".replace('BOUND',str(bound))
            base = compile_program(source, '-asm')
            opt = compile_program(source, '-asm', '-opt')
            for args in [(317,37), (-2,62), (-2,61), (0,-1), (0,0),
                         (1,2147483616), (1,2147483617), (2147483647,1),
                         (-2147483648, 0), (1073741824, -2147483648)]:
                with self.subTest(bound=bound,args=args):
                    self.assertEqual(execute(opt, args), execute(base, args))

    def test_unroll_boundaries_and_affine_index(self):
        source = """int main() {
            int n=getint(); int a=getint(); int b=getint();
            int i=0; int sum=0;
            while(i<n){sum=(sum+(i*a+b)%1024)%10007; i=i+1;}
            putint(i); return sum;
        }"""
        ir = compile_program(source, '-ir', '-opt')
        self.assertIn(', -4', ir)
        self.assertNotRegex(ir, r'mul i32 %m2r\.\d+, %t\d+')
        base = compile_program(source, '-asm')
        opt = compile_program(source, '-asm', '-opt')
        for n in (-2147483648, -3, 0, 1, 2, 3, 4, 5, 7, 8, 9, 31, 32, 33):
            for step, bias in [(317, 37), (-19, -3), (2147483647, 2147483647)]:
                inputs = (n, step, bias)
                with self.subTest(inputs=inputs):
                    self.assertEqual(execute(opt, inputs), execute(base, inputs))

    def test_grouped_remainders_and_signed_fallback(self):
        source = """int main(){
            int s=getint(); int i=0; int n=getint();
            while(i<n){s=(s+(i*317+37)%1024)%10007; i=i+1;}
            putint(s);return i;
        }"""
        ir = compile_program(source, '-ir', '-opt')
        # One remainder per batch and one in the scalar fallback.
        self.assertEqual(ir.count(', 10007\n'), 2)
        base = compile_program(source, '-asm')
        opt = compile_program(source, '-asm', '-opt')
        for s in (-2147483648, -10007, -5, 0, 9999, 2**30-1, 2**30, 2147483647):
            for n in (-1, 0, 3, 4, 5, 8, 19, 63):
                with self.subTest(s=s, n=n):
                    self.assertEqual(execute(opt, (s,n)), execute(base, (s,n)))

    def test_grouped_linear_terms(self):
        source = """int main(){
            int a=getint(); int b=getint(); int s=0; int i=0;
            while(i<67){s=(s+(i*3+a)+(i*5+b))%101; i=i+1;}
            putint(s);return i;
        }"""
        base = compile_program(source, '-asm')
        opt = compile_program(source, '-asm', '-opt')
        for args in [(317,37), (65535,65535), (-3,1), (2147483647,19)]:
            self.assertEqual(execute(opt, args), execute(base, args))

    def test_intermediate_remainders_observed(self):
        source = """int main(){
            int s=0; int total=0; int i=0;
            while(i<35){s=(s+(i*317+37)%1024)%101; total=total+s; i=i+1;}
            putint(total);return s;
        }"""
        base = compile_program(source, '-asm')
        opt = compile_program(source, '-asm', '-opt')
        self.assertEqual(execute(opt), execute(base))

    def test_fixed_bound_with_and_without_remainder(self):
        for bound in (16, 17, 18, 19, 64):
            source = """int main(){int s=getint(); int i=0;
                while(i<BOUND){s=(s+i*13+7)%10007; i=i+1;}
                putint(i);return s;}""".replace('BOUND', str(bound))
            base = compile_program(source, '-asm')
            opt = compile_program(source, '-asm', '-opt')
            self.assertEqual(execute(opt, (-317,)), execute(base, (-317,)))

    def test_remainder_test_and_signed_result(self):
        for action in ('return 7;', 'return r;'):
            source = ('int main(){int x=getint();int r=x%8;'
                      'if(r==0)return 1;' + action + '}')
            base = compile_program(source, '-asm')
            opt = compile_program(source, '-asm', '-opt')
            for value in (-2147483648, -17, -16, -3, 0, 8, 9):
                self.assertEqual(execute(opt, (value,)), execute(base, (value,)))

    def test_unroll_parallel_updates(self):
        source = """int main(){
            int n=getint(); int x=1;int y=2;int i=0;
            while(i<n){int tmp=x; x=y; y=tmp+i; i=i+1;}
            return x*10+y;
        }"""
        base = compile_program(source, '-asm')
        opt = compile_program(source, '-asm', '-opt')
        for n in range(20):
            self.assertEqual(execute(opt, (n,)), execute(base, (n,)))

    def test_loop_bound_that_changes_each_iteration(self):
        source = """int main(){
            int n=getint(); int i=0;int s=0;
            while(i<n){s=s+i; n=n-1; i=i+1;}
            return s;
        }"""
        base = compile_program(source, '-asm')
        opt = compile_program(source, '-asm', '-opt')
        for n in range(18):
            self.assertEqual(execute(opt, (n,)), execute(base, (n,)))

    def test_tail_call_multiple_paths_and_unchanged_argument(self):
        source = """int f(int n,int a,int b,int k) {
            if(n<=0)return a;
            if(n%2==0)return f(n-1,b,a+k,k);
            return f(n-1,(a*3+b)%10007,b,k);
        }
        int main(){return f(getint(),703,19,5);}"""
        ir = compile_program(source, '-ir', '-opt')
        self.assertEqual(ir.count('call i32 @f('), 1)
        base = compile_program(source, '-asm')
        opt = compile_program(source, '-asm', '-opt')
        for n in (-5,0,1,2,3,7,21,100):
            self.assertEqual(execute(opt, (n,)), execute(base, (n,)))

    def test_nested_counted_loop_restarts(self):
        source = """int main(){
            int n=getint(); int s=0; int i=0;
            while(i<5){
                int j=0;
                while(j<n){s=(s+j*(i+2)+7)%10007; j=j+1;}
                i=i+1;
            }
            return s;
        }"""
        base = compile_program(source, '-asm')
        opt = compile_program(source, '-asm', '-opt')
        for n in (-3,0,2,4,7,16,21):
            self.assertEqual(execute(opt, (n,)), execute(base, (n,)))

    def test_inline_chain_preserves_loop_counter(self):
        source = """int inc(int x) { return x + 1; }
        int main() {
            int s = 0; int j = 0;
            while (j < 5) {
                s = inc(s); s = inc(s); s = inc(s);
                j = j + 1;
            }
            return s;
        }"""
        self.assertEqual(execute(compile_program(source, '-asm', '-opt')), (15, []))

    def test_nested_loop_after_multiple_inlines(self):
        calls = ''.join(f's = s + f(a + i, b + {k});' for k in range(8))
        source = """int f(int x, int y) { return (x * 317 + y) % 10007; }
        int main() {
            int n = getint(); int a = getint(); int b = getint();
            int i = 0; int s = 0;
            while (i < n) {
                int j = 0;
                while (j < 5) {
                    """ + calls + """
                    j = j + 1;
                }
                i = i + 1;
            }
            putint(s); return 0;
        }"""
        base = compile_program(source, '-asm')
        opt = compile_program(source, '-asm', '-opt')
        for n in (0, 1, 4):
            inputs = (n, 317, 11)
            self.assertEqual(execute(opt, inputs), execute(base, inputs))

    def test_loop_invariant_and_phi_simplification(self):
        source = 'int main(){int n=getint(); int i=0; int sum=0; while(i<3){sum=sum+(n+2); i=i+1;} return sum;}'
        ir = compile_program(source, '-ir', '-opt')
        self.assertLess(ir.index('add i32 %t1, 2'), ir.index('while.cond'))
        branch = 'int main(){int x=getint(); if(1) x=x+1; else x=x+9; return x;}'
        result = compile_program(branch, '-ir', '-opt')
        self.assertNotIn('if.else', result)
        self.assertNotIn('phi i32', result)

    def test_weighted_layout_preserves_loop_edges(self):
        source = 'int main(){int n=getint();int i=0;while(i<n){i=i+1;}return i;}'
        ir = compile_program(source, '-ir', '-opt')
        self.assertLess(ir.index('entry:'), ir.index('while.body1:'))
        self.assertLess(ir.index('while.body1:'), ir.index('while.cond0:'))
        self.assertIn('br label %while.cond0', ir)
        base = compile_program(source, '-asm')
        optimized = compile_program(source, '-asm', '-opt')
        for value in (-1, 0, 1, 5):
            self.assertEqual(execute(base, (value,)), execute(optimized, (value,)))

if __name__ == '__main__':
    unittest.main()
