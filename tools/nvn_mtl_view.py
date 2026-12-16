#!/usr/bin/env python3
"""nvn_mtl_view.py <nvn_mtl.m> <出目录>：给 NVN 单测生成 nvn_mtl.m 的「一次编译、各单测共用」两件套。

单测要拿 nvn_mtl.m 里的内部状态与函数（文件级 static），原先各自 #include 整个 nvn_mtl.m（预处理后二十多万行），
每个单测都把它整编一遍：改一行 nvn_mtl.m，一百多个单测全部冷编，单测自己的代码只占编译的一成多。现在：
  nvn_mtl_shared.m  共用对象的源：nvn_mtl.m 原文，仓库里有文件级状态的 .inc / .h 原地展开；文件级 static 改成隐藏可见性的外部符号
                    （NVN_HIDDEN，只在单测可执行文件内可见），只读的 static const 对象与 static inline 不动。编一次，打成 libnvn_mtl_view.a
  nvn_mtl_view.h    同一份展开文本的声明视图：函数去函数体只留原型、变量改 extern 声明、@implementation 去掉，类型 / 宏 / @interface /
                    static inline 原样；去掉注释与行号标记——只改函数体或注释时视图逐字不变，单测编译命中缓存、只重链。
                    单测 #include "nvn_mtl_view.h" 代替 #include "../gfx/nvn/nvn_mtl.m"，链上面那个库
  nvn_mtl_view.d    make 依赖（读过的每个仓库文件）
状态只有一份（共用对象里），单测与 nvn_mtl.m 的代码读写同一个变量，同原先同一翻译单元的语义。会让状态分叉的写法一律变成编译 / 链接错，不会静默：
  - 声明视图里保留函数体的 static inline 若含可写的局部 static（含展开出 static 的宏）：不保留，改成共用对象里的一个真函数、视图里只留原型；
  - 共用对象用 -fno-common 编：文件级 static 改成外部符号后若和链接里别的全局符号同名，报重复符号（不会被同名的真定义静默顶掉）；
  - 视图里的 extern 声明若在共用对象里没有定义（例如被单测用到、却在别的翻译单元），链接报未定义。
认不出的文件级写法一律报错退出（退出码 1），不生成残缺的视图：宏展开出的文件级函数 / 声明（看不见里面是什么）、
文件级用到宏体里带 static 的宏、分不出是变量声明还是别的的文件级语句。遇到了就把写法改成普通 C，或在这里教会它。
"""
import os
import re
import sys

WORD = re.compile(r"[A-Za-z_]\w*")
INC = re.compile(r'^\s*#\s*(?:include|import)\s+"([^"]+)"(.*)$')
ONCE = re.compile(r"^\s*#\s*pragma\s+once\b")
INLINE = re.compile(r"\b(?:inline|__inline__|__inline)\b")
ATTR = re.compile(r"\b(?:__attribute__|API_AVAILABLE|API_UNAVAILABLE|NS_[A-Z_]+|__asm__|asm)\s*\(")
# 引号 include 的查找顺序：所在目录，再按单测编译行的 -I；第三方与构建目录里的头不展开（照原样 include）
IDIRS = ["runtime/include", "graphics/nvn/host", "graphics/nvn/gfx/nvn", "graphics/nvn/gfx/nvn/include"]


def die(msg):
    sys.exit(f"nvn_mtl_view.py：{msg}")


def read(p):
    with open(p, encoding="utf-8", errors="surrogateescape") as f:
        return f.read()


def lexeme_end(s, j):
    """s[j] 起是注释 / 字符串 / 字符字面量时返回它的结尾，否则 -1"""
    n = len(s)
    if s.startswith("//", j):
        e = s.find("\n", j)
        return n if e < 0 else e
    if s.startswith("/*", j):
        e = s.find("*/", j + 2)
        return n if e < 0 else e + 2
    if s[j] in "\"'":
        e = j + 1
        while e < n and s[e] != s[j]:
            e += 2 if s[e] == "\\" else 1
        return e + 1
    return -1


def directive_end(s, j):
    """j 在行首（可带空白）且是预处理行时返回行尾（含续行），否则 -1"""
    if j and s[j - 1] != "\n":
        return -1
    k = j
    while k < len(s) and s[k] in " \t":
        k += 1
    if k >= len(s) or s[k] != "#":
        return -1
    e = j
    while True:
        e2 = s.find("\n", e)
        if e2 < 0:
            return len(s)
        if s[e2 - 1] != "\\":
            return e2
        e = e2 + 1


def code_only(s):
    s = re.sub(r"(?m)^[ \t]*#(?:[^\n]*\\\n)*[^\n]*$", "", s)
    return re.sub(r"//[^\n]*|/\*.*?\*/", "", s, flags=re.S)


def match_brace(s, j):
    d = 0
    while j < len(s):
        e = lexeme_end(s, j)
        if e >= 0:
            j = e
            continue
        if s[j] == "{":
            d += 1
        elif s[j] == "}":
            d -= 1
            if d == 0:
                return j
        j += 1
    die("花括号不配对")


def find_end(s, j):
    """@interface / @protocol / @implementation 之后、花括号外的第一个 @end，返回它之后的位置"""
    j, d = j + 1, 0
    while j < len(s):
        e = lexeme_end(s, j)
        if e >= 0:
            j = e
            continue
        if s[j] == "{":
            d += 1
        elif s[j] == "}":
            d -= 1
        elif d == 0 and s.startswith("@end", j) and not (s[j + 4:j + 5].isalnum() or s[j + 4:j + 5] == "_"):
            return j + 4
        j += 1
    die("@interface / @implementation 没有 @end")


def drop_attrs(t):
    while (m := ATTR.search(t)):
        j, d = m.end() - 1, 0
        while j < len(t):
            d += {"(": 1, ")": -1}.get(t[j], 0)
            if d == 0:
                break
            j += 1
        t = t[:m.start()] + t[j + 1:]
    return t


def fname(head):
    m = re.search(r"([A-Za-z_]\w*)\s*\(", drop_attrs(code_only(head)))
    return m.group(1) if m else None


def const_obj(code):
    """static 声明的对象本身只读（static const T x / x[]、T *const x）：各翻译单元各一份也不会分叉"""
    h = drop_attrs(re.split(r"[=;]", code, maxsplit=1)[0]).strip()
    if not re.match(r"static\b", h) or "(" in h:
        return False
    return bool(re.search(r"\*\s*const\s+\w+\s*(\[[^\]]*\]\s*)*$", h) or (re.search(r"\bconst\b", h) and "*" not in h))


STATIC_MACROS = set()   # 宏体里声明 static 的宏（展开在函数体里就是局部 static）
FUNC_MACROS = set()     # 全部函数式宏名：文件级出现「宏名(…) {」或「宏名(…);」= 宏展开出的定义 / 声明，认不出


def local_static(body):
    """函数体里有可写的局部 static（直接写的，或展开出 static 的宏）"""
    c = code_only(body)
    if any(not const_obj(m.group(0)) for m in re.finditer(r"\bstatic\b[^;]*;", c)):
        return True
    return any(re.search(rf"\b{re.escape(name)}\s*\(", c) for name in STATIC_MACROS)


# ---------- 展开 ----------
class Expander:
    def __init__(self, root):
        self.root, self.seen, self.deps, self._stateful = root, set(), [], {}

    def rel(self, p):
        return os.path.relpath(p, self.root)

    def resolve(self, d, name):
        for c in [os.path.join(d, name)] + [os.path.join(self.root, i, name) for i in IDIRS]:
            if os.path.isfile(c):
                c = os.path.normpath(c)
                r = self.rel(c)
                return None if r.startswith(("..", "build/")) or "third_party" in r else c
        return None

    def stateful(self, p):
        """头里有每个翻译单元各一份的实体（文件级非 inline 的 static 函数 / 可写 static 变量）→ 展开进共用对象"""
        if p not in self._stateful:
            self._stateful[p] = "NVN_HIDDEN" in expose(read(p))
        return self._stateful[p]

    @staticmethod
    def reincludable(text):
        """第二次出现可以跳过：有守卫（#pragma once / 开头 #ifndef），或整份只有预处理行（宏同值重定义无害）"""
        if any(ONCE.match(l) for l in text.split("\n")):
            return True
        body = re.sub(r"//[^\n]*|/\*.*?\*/", "", text, flags=re.S)
        if all(not l.strip() or l.lstrip().startswith("#") for l in body.split("\n")):
            return True
        m = re.search(r"^\s*#\s*(\w+)", body, re.M)
        return bool(m and m.group(1) == "ifndef")

    def expand(self, p):
        self.deps.append(p)
        out, d = [f'#line 1 "{self.rel(p)}"'], os.path.dirname(p)
        for i, ln in enumerate(read(p).split("\n")):
            if ONCE.match(ln):
                out.append("// （#pragma once：展开时按文件去重）")
                continue
            m = INC.match(ln)
            tgt = self.resolve(d, m.group(1)) if m else None
            if tgt and not tgt.endswith(".inc") and not self.stateful(tgt):
                self.deps.append(tgt)
                out.append(f'#include "{self.rel(tgt)}"{m.group(2)}')   # 纯声明的头照常 include（守卫照常），路径改成仓库根相对
                continue
            if tgt:
                if tgt in self.seen:
                    if not self.reincludable(read(tgt)):
                        die(f"没有守卫的 {self.rel(tgt)} 被展开第二次")
                    out.append(f"// （已展开过 {self.rel(tgt)}）")
                    continue
                self.seen.add(tgt)
                out.append(self.expand(tgt))
                out.append(f'#line {i + 2} "{self.rel(p)}"')
                continue
            out.append(ln)
        return "\n".join(out)


# ---------- 共用对象：文件级 static → NVN_HIDDEN ----------
def expose(s):
    out, j, depth = [], 0, 0
    while j < len(s):
        e = directive_end(s, j)
        if e < 0:
            e = lexeme_end(s, j)
        if e >= 0:
            out.append(s[j:e])
            j = e
            continue
        c = s[j]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
        elif c.isalpha() or c == "_":
            m = WORD.match(s, j)
            if depth == 0 and m.group(0) in STATIC_MACROS and re.match(r"\s*\(", s[m.end():]):
                die(f"文件级用到宏体里带 static 的宏 {m.group(0)}（展开后是文件级 static，认不出）")
            if m.group(0) == "static" and depth == 0:
                head = code_only(re.split(r"[;{=]", s[m.end():m.end() + 400], maxsplit=1)[0])
                inl = INLINE.search(head)
                if inl and "(" in head:
                    b = s.find("{", m.end())
                    if b >= 0 and not re.search(r"[;=]", code_only(s[m.end():b])) and local_static(s[b:match_brace(s, b) + 1]):
                        # 含可写局部 static 的 static inline：改成共用对象里的一个真函数，局部状态只一份
                        k = s.index(inl.group(0), m.end())
                        out.append("NVN_HIDDEN" + s[m.end():k])
                        j = k + len(inl.group(0))
                        continue
                elif not const_obj(code_only(s[m.start():m.end() + 400]).split(";")[0] + ";"):
                    out.append("NVN_HIDDEN")
                    j = m.end()
                    continue
            out.append(m.group(0))
            j = m.end()
            continue
        out.append(c)
        j += 1
    return "".join(out)


# ---------- 声明视图 ----------
KEEP = set()   # 视图里保留函数体的 static inline：它们在前面的原型也留 static


def first_code(s):
    j = 0
    while j < len(s):
        if s[j] in " \t\n":
            j += 1
            continue
        e = directive_end(s, j)
        if e < 0 and s[j] in "/" and s[j + 1:j + 2] in ("/", "*"):
            e = lexeme_end(s, j)
        if e >= 0:
            j = e
            continue
        return j
    return j


def drop_static(s):
    j = first_code(s)
    m = re.compile(r"\bstatic\b\s*").search(s, j)
    return s[:m.start()] + s[m.end():] if m and not re.search(r"//|/\*", s[j:m.start()]) else s


def proto(head):
    return head if fname(head) in KEEP or INLINE.search(code_only(head)) else drop_static(head)


def strip_inits(s):
    """每个声明符去掉初值（深度 0 的 = 到下一个深度 0 的 , 或 ;）"""
    out, d, j, skip = [], 0, 0, False
    while j < len(s):
        e = lexeme_end(s, j)
        if e >= 0:
            if not skip:
                out.append(s[j:e])
            j = e
            continue
        c = s[j]
        d += 1 if c in "([{" else -1 if c in ")]}" else 0
        if d == 0 and c == "=":
            skip = True
            while out and out[-1] in (" ", "\t"):
                out.pop()
        elif d == 0 and c in ",;":
            skip = False
        if not skip:
            out.append(c)
        j += 1
    return "".join(out)


def is_func(h):
    t = h.strip()
    if not t or "=" in re.sub(r"\([^()]*\)", "", t) or re.match(r"(typedef|struct|union|enum)\b", t):
        return False
    return drop_attrs(t).rstrip().endswith(")")


def decl(stmt):
    c = code_only(stmt).strip()
    if not c or c.startswith(("typedef", "@", "extern", "_Static_assert", "static_assert")) \
            or re.match(r"(struct|union|enum)\b[^=(]*(\{.*\})?\s*;$", c, re.S):
        return stmt
    m = WORD.match(drop_attrs(c).lstrip())
    if m and m.group(0) in FUNC_MACROS and re.match(r"\s*\(", drop_attrs(c).lstrip()[m.end():]):
        die(f"文件级的 {m.group(0)}(…); 是宏展开出的声明，认不出：{oneline(c)}")
    t = drop_attrs(c)
    i = t.find("(")
    if i > 0 and "=" not in t[:i] and not re.match(r"\s*[\^*]", t[i + 1:]) and t.rstrip(" ;\n").endswith(")"):
        return proto(stmt)                       # 函数原型：第一个括号紧跟名字、里面不是 * / ^（(*name)(…) / (^name)(…) 是变量，走下面）
    if const_obj(c):
        return stmt                              # 只读对象原样（常量表达式要用）
    s = strip_inits(drop_static(stmt))
    if not plain_var(code_only(s)):
        die(f"文件级语句认不出是不是变量声明：{oneline(c)}")
    k = first_code(s)
    return s[:k] + "extern " + s[k:]


def oneline(t):
    return re.sub(r"\s+", " ", t).strip()[:160]


def plain_var(c):
    """去掉初值后的变量声明：类型词 + 声明符（* / 数组 / 函数指针 / 块指针 / ObjC 协议限定），逗号分隔，分号结尾"""
    t = drop_attrs(c).strip()
    t = re.sub(r"\{[^{}]*\}", "", t)          # struct / union / enum 体（嵌套一层够用，深了会剩花括号 → 不认）
    t = re.sub(r"\{[^{}]*\}", "", t)
    t = re.sub(r"\[[^\[\]]*\]", "", t)
    if not re.fullmatch(r"[\w\s*,()^<>]+;", t):
        return False
    t = re.sub(r"(?<=\))\s*\([^()]*\)", "", t)   # 函数指针 / 块指针的参数表（紧跟在声明符的右括号后）
    return bool(re.search(r"\w\s*\)?\s*;$", t))


def view(s):
    res, buf, j = [], [], 0
    pending = lambda: code_only("".join(buf)).strip()   # 只算代码：语句前的注释不算「语句进行中」
    while j < len(s):
        e = directive_end(s, j)
        if e >= 0:
            if pending():
                buf.append(s[j:e])               # 语句中间的预处理行留在语句里
            else:
                res.append("".join(buf))
                buf = []
                res.append(s[j:e])
            j = e
            continue
        e = lexeme_end(s, j)
        if e >= 0:
            buf.append(s[j:e])
            j = e
            continue
        if not pending() and (s.startswith("@interface", j) or (s.startswith("@protocol", j) and not re.match(r"@protocol\s+[\w\s,]+;", s[j:j + 300]))):
            e = find_end(s, j)
            res.append("".join(buf) + s[j:e])
            buf, j = [], e
            continue
        if s.startswith("@implementation", j):
            res.append("".join(buf) + "/* （@implementation 在共用对象里） */")
            buf, j = [], find_end(s, j)
            continue
        c = s[j]
        if c == ";":
            buf.append(";")
            res.append(decl("".join(buf)))
            buf, j = [], j + 1
            continue
        if c == "{":
            head, end = "".join(buf), match_brace(s, j)
            h = code_only(head)
            if is_func(h):
                if fname(head) in FUNC_MACROS:
                    die(f"文件级的 {fname(head)}(…) {{…}} 是宏展开出的定义，认不出：{oneline(h)}")
                if INLINE.search(h) and re.search(r"\bstatic\b", h) and not local_static(s[j:end + 1]):
                    res.append(head + s[j:end + 1])
                    KEEP.add(fname(head))
                else:
                    res.append(proto(INLINE.sub("", head)) + ";")
                buf, j = [], end + 1
                continue
            buf.append(s[j:end + 1])             # 类型体 / 初值 / 实例变量：并进当前语句，等分号
            j = end + 1
            continue
        buf.append(c)
        j += 1
    res.append("".join(buf))
    return "".join(res)


def bare(s):
    """去注释、去 #line、连续空行并成一行（字符串里的不动）"""
    out, j = [], 0
    while j < len(s):
        e = lexeme_end(s, j)
        if e >= 0:
            if s[j] in "\"'":
                out.append(s[j:e])
            elif s[j + 1] == "*":
                out.append(" ")
            j = e
            continue
        out.append(s[j])
        j += 1
    lines = [l.rstrip() for l in "".join(out).split("\n") if not re.match(r"\s*#line\b", l)]
    return re.sub(r"\n{3,}", "\n\n", "\n".join(lines))


def main():
    if len(sys.argv) != 3:
        die("用法：nvn_mtl_view.py <nvn_mtl.m> <出目录>")
    src, out = os.path.abspath(sys.argv[1]), sys.argv[2]
    root = os.getcwd()
    ex = Expander(root)
    ex.seen.add(src)
    text = ex.expand(src)
    for m in re.finditer(r"(?m)^[ \t]*#[ \t]*define[ \t]+(\w+)\((?:[^\n]*\\\n)*[^\n]*", text):
        FUNC_MACROS.add(m.group(1))
        if re.search(r"\bstatic\b", m.group(0)):
            STATIC_MACROS.add(m.group(1))
    view(text)                                   # 第一遍只收 KEEP（原型在定义之前）
    os.makedirs(out, exist_ok=True)
    gen = "// 生成文件（tools/nvn_mtl_view.py）：不要手改\n"
    files = {
        # 共用对象：薄壳 .m 再 include 展开文本，nvn_mtl.m 里 __INCLUDE_LEVEL__ > 0 的分支（单测编它时关优化）同原先单测整份 include 时一致
        "nvn_mtl_shared.m": gen + '#define NVN_HIDDEN __attribute__((visibility("hidden")))\n#include "nvn_mtl_shared.inc"\n',
        "nvn_mtl_shared.inc": gen + expose(text) + "\n",
        "nvn_mtl_view.h": gen + "#pragma once\n" + bare(view(text)) + "\n",
    }
    for name, body in files.items():
        p = os.path.join(out, name)
        if not os.path.exists(p) or read(p) != body:   # 内容没变不改时间戳（视图不变时单测不重编）
            with open(p + ".tmp", "w", encoding="utf-8", errors="surrogateescape") as f:
                f.write(body)
            os.replace(p + ".tmp", p)
    deps = " ".join(sorted({ex.rel(d) for d in ex.deps}))
    with open(os.path.join(out, "nvn_mtl_view.d"), "w") as f:
        f.write(f"{out}/nvn_mtl_view.stamp: {deps}\n")


if __name__ == "__main__":
    main()
