#!/usr/bin/env python3
"""四维度性能分解：把每个维度拆成可验证的细分条目并给出占用。

用法: python tests/bench/dimension_breakdown.py

每条细分都是通过"剥离组件"的微基准测得: 构造只含该操作的循环,
测 native 每迭代耗时。这样能定位真正的瓶颈, 而不是靠猜。
"""
import subprocess, json, os, sys

BIN = os.environ.get("JMS_BIN", "./build/jms.exe")
CMP = "build/cmp"
MICRO = "build/micro"
N_ARITH = 2000000
N_BRANCH = 300000
N_CALL_FIB = 24

def run_bench(img, eng="native", iters=7, warmup=3, extra=None):
    cmd = [BIN, "bench", img, "--engine=" + eng, "--iters=%d" % iters,
           "--warmup=%d" % warmup, "--json"]
    if extra: cmd += extra
    vals = []
    for _ in range(3):                      # 3 轮取最小, 降噪
        r = subprocess.run(cmd, capture_output=True, text=True)
        try:
            d = json.loads(r.stdout)
            vals.append(d["p50_us"] / 1000.0)
        except Exception:
            return None
    return min(vals) if vals else None

def c_bench(name, arg="5"):
    vals = []
    for _ in range(5):
        r = subprocess.run([os.path.join(CMP, name + ".exe"), arg],
                           capture_output=True, text=True)
        try: vals.append(float(r.stdout.split()[0]))
        except Exception: pass
    return min(vals) if vals else None

def micro(src, tag, n):
    p = os.path.join(MICRO, tag + ".jms")
    img = os.path.join(MICRO, tag + ".msrt")
    open(p, "w").write(src % n)
    b = subprocess.run([BIN, "-build", p, img], capture_output=True)
    if b.returncode: return None
    t = run_bench(img, extra=["--max-steps=100000000"])
    return (t, t * 1e6 / n) if t else None

def section(title):
    print("\n" + "=" * 64)
    print(title)
    print("=" * 64)

# ---------------------------------------------------------------- 基线
section("1. 四维度总览 (C vs JMS native, 越小越好)")
print("%-9s %10s %10s %10s %12s" % ("维度", "C(ms)", "JMS(ms)", "JMS/C", "迭代数"))
imgs = {
    "arith":   ("build/an_arith.msrt",   N_ARITH),
    "branch":  ("build/an_branch.msrt",  N_BRANCH),
    "calls":   ("build/an_calls.msrt",   None),
    "sparse":  ("build/an_sparse.msrt",  N_BRANCH),
}
for name, (img, iters) in imgs.items():
    c = c_bench(name)
    j = run_bench(img)
    if c and j:
        print("%-9s %10.3f %10.3f %9.1f%% %12s" %
              (name, c, j, 100.0 * c / j, iters or "fib(24)"))
    else:
        why = "native 不支持该 opcode 子集" if not j else "C 基准缺失"
        print("%-9s %10s %10s %10s %12s  <- %s" %
              (name, "-", "-", "-", iters or "fib(24)", why))

# ---------------------------------------------------------------- 微基准
section("2. 单操作成本 (native, 1000000 次迭代)")
micros = {
    "空循环 (基线)":       "int main(){int i=0;int a=0;while(i<%d){i=i+1;}return a;}",
    "整数加 a=a+i":        "int main(){int i=0;int a=0;while(i<%d){a=a+i;i=i+1;}return a%%65536;}",
    "整数乘 a=a*3":        "int main(){int i=0;int a=1;while(i<%d){a=a*3;i=i+1;}return a%%65536;}",
    "除以常量 i/7":        "int main(){int i=0;int a=0;while(i<%d){a=a+i/7;i=i+1;}return a%%65536;}",
    "取模 2^k (i%8)":      "int main(){int i=0;int a=0;while(i<%d){a=a+i%%8;i=i+1;}return a%%65536;}",
    "取模大常数 %2147483647": "int main(){int i=0;int a=0;while(i<%d){a=a+i%%2147483647;i=i+1;}return a%%65536;}",
}
print("%-26s %12s %12s" % ("操作", "总耗时(ms)", "ns/迭代"))
base = None
for label, tmpl in micros.items():
    r = micro(tmpl, "mk_" + str(len(label)), 1000000)
    if not r: 
        print("%-26s %s" % (label, "compile failed")); continue
    t, per = r
    if base is None: base = per
    print("%-26s %12.3f %12.2f  (+%.2f vs 空循环)" % (label, t, per, per - base))

# ---------------------------------------------------------------- branch 剥离
section("3. branch 组件剥离 (300000 次迭代)")
branch_micros = [
    ("空循环",              "int main(){int i=0;int a=0;while(i<%d){i=i+1;}return a;}"),
    ("+LCG乘加取模",        "int main(){int i=0;int s=12345;while(i<%d){s=(s*1103515245+12345)%%2147483647;i=i+1;}return s;}"),
    ("+取模8",              "int main(){int i=0;int a=0;int s=12345;while(i<%d){s=(s*1103515245+12345)%%2147483647;a=a+s%%8;i=i+1;}return a;}"),
    ("+8路分派(完整branch)", None),   # 用实际映像
]
prev = None
for label, src in branch_micros:
    if src is None:
        t = run_bench("build/an_branch.msrt")
        per = t * 1e6 / N_BRANCH if t else None
    else:
        r = micro(src, "bk_" + str(len(label)), N_BRANCH)
        per = r[1] if r else None
    if per is None:
        print("%-24s %s" % (label, "n/a")); continue
    delta = "" if prev is None else "增量 +%.2f ns" % (per - prev)
    print("%-24s %8.2f ns/迭代  %s" % (label, per, delta))
    prev = per

print("\n注: 所有数字取 3 轮最小值以降低噪声; 机器负载波动时读数会漂移。")
