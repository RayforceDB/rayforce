#!/usr/bin/env python3
"""The product of forms for the membership rule through a call (#2054).

Every cell is a query whose output calls a lambda literal whose body calls
in or not-in.  Its written twin is the body with each parameter replaced by
the text of its argument.  The rule each cell is held to: the query answers
exactly as the same query on the base build when the class does not take
the call, and exactly as the query written with the twin when it does --
value, effect count and error class alike.  Never a third answer.

The class (in_class below) mirrors the gate in src/ops/query.c
(in_lambda_twin): one body; arguments without an effect; every call in the
body headed by a builtin no parameter, column or local hides, and no form
that binds a name, runs statements or nests a query; no other name bound by
a local of the query's frame; a keyless select or update output (no by:).

Three spellings: a lambda whose body calls in (#2054), a lambda called
inside in's atom (#2063), whose twin is the atom it stands for, and both made
through a named call (#2062): a global lambda called by its name (one a call
returned, capturing nothing, among them), or apply of a lambda to two atoms
written as such, beside ways not taken (recursion).  A named
lambda's body reads its other names as columns or globals, so one naming a
local of the enclosing function is not taken.  A fourth spelling (#2160,
helper) calls a helper that calls the lambda: by name, two levels down,
through a lambda written in place and through apply; the callee is written
in place in the caller's twin, and mutual recursion keeps its call.
A fifth (#2161, closure) calls a closure: one whose captured value is an
atom is written with that value in the capture's place, one holding a
vector, a list or a string keeps its call.
A do in apply's argument runs once before the query (apply_args).

Usage (each takes --spell=body, atom, named, helper or closure to keep one spelling):
  in_twin_product.py run BASE_BIN OUT_DIR          answers of the base build
  in_twin_product.py check BASE_DIR FIX_BIN [BASE_BIN]
                                                   a build against them; with
                                                   BASE_BIN a cell that differs
                                                   is run on both builds under
                                                   the same histories (GAP)
  in_twin_product.py emit OUT.rfl [N]             N taken cells as a test,
                                                   each the equality of the
                                                   form and its twin
The sample is chosen by a fixed hash, so the file is reproducible.
"""
import hashlib, itertools, os, re, subprocess, sys

COLS = {  # column: (atom of its type, another atom, a vector of its type)
    's': ("'x", "'q", "['x 'b]"),
    'c': ('"b"', '"zz"', '(list "b" "zz")'),
    'n': ('1', '7', '[1 7]'),
    'f': ('1.5', '9.5', '[1.5 9.5]'),
    'd': ('2024.01.02', '2024.02.02', '[2024.01.02 2024.02.02]'),
    'i': ('1i', '7i', '[1i 7i]'),
    'g': ('1.5e', '9.5e', '[1.5e 9.5e]'),
    'b': ('true', 'false', '[true false]'),
    'p': ('2024.01.01D10:00:00.000000000', '2024.02.01D00:00:00.000000000',
          '[2024.01.01D10:00:00.000000000 2024.02.01D00:00:00.000000000]'),
    'm': ('10:00:00.000', '11:00:00.000', '[10:00:00.000 11:00:00.000]'),
}
SETUP = r'''(set t (table [s c n k f d i g b p m] (list ['x 'b 'ax] (list "ax" "b" "xa") [1 2 3] [1 1 2] [1.5 0Nf 3.0] [2024.01.01 2024.01.02 0Nd] [1i 0Ni 3i] [1.5e 0Ne 3.0e] [true true true] [2024.01.01D10:00:00.000000000 0Np 2024.01.03D10:00:00.000000000] [10:00:00.000 0Nt 12:00:00.000])))
(set E (take t 0))
(set S ['x 'b 'ax])
(set cnt 0)
(set zz 0)
(.sys.exec "rm -rf ROOT")
(.db.splayed.set "ROOT/2024.01.01/t/" (at t [0 1]) "ROOT/.sym")
(.db.splayed.set "ROOT/2024.01.02/t/" (at t [2]) "ROOT/.sym")
(set P (.db.parted.get "ROOT/" 't))
'''
GLOBALS = "(set s ['q]) (set n [9]) (set k [5]) (set v 'x) (set w 1)\n"

# ---- bodies: (name, params, statements, builtin-only) ---------------------
# `a`/`b` are the parameter names, `C` the column.
def bodies(C, pa, pb):
    yield 'in',      [pa],     ['(in %s %s)' % (pa, C)], True
    yield 'notin',   [pa],     ['(not-in %s %s)' % (pa, C)], True
    yield 'colleft', [pa],     ['(in %s %s)' % (C, pa)], True
    yield 'not',     [pa],     ['(not (in %s %s))' % (pa, C)], True
    yield 'if',      [pa],     ['(if (> (count %s) 0) (in %s %s) false)' % (pa, pa, C)], True
    yield 'and-k',   [pa],     ['(and (in %s %s) (> (first k) 0))' % (pa, C)], True
    yield 'count',   [pa],     ['(count (in %s %s))' % (pa, C)], True
    yield 'two',     [pa, pb], ['(in %s %s)' % (pa, pb)], True
    yield 'unused',  [pa, pb], ['(in %s %s)' % (pa, C)], True
    yield 'let',     [pa],     ['(let w2 %s)' % pa, '(in w2 %s)' % C], False
    yield 'effect',  [pa],     ['(do (set cnt (+ cnt 10)) (in %s %s))' % (pa, C)], False
    yield 'stmts',   [pa],     ['(set zz 1)', '(in %s %s)' % (pa, C)], False
    yield 'nested',  [pa],     ['((fn [w3] (in w3 %s)) %s)' % (C, pa)], False
    yield 'local',   [pa],     ['(in %s z)' % pa], True     # z: a local inside a function
    yield 'zero',    [],       ['(in %s %s)' % (COLS[C][0], C)], True
    yield 'letcol',  [pa],     ['(let %s 1)' % C, '(in %s %s)' % (pa, C)], False
    yield 'effin',   [pa],     ['(in (do (set cnt (+ cnt 10)) %s) %s)' % (pa, C)], False
    yield 'branch',  [pa, pb], ['(if (in %s %s) true %s)' % (pa, C, pb)], True   # pb read only in a branch
    yield 'dup',     [pa, pa], ['(in %s %s)' % (pa, C)], False   # two parameters of one name: not taken
    yield 'rand',    [pa],     ['(in (count (rand 3 10)) %s)' % pa], False   # a twin with an effect
    yield 'randset', [pa],     ['(in %s (til (count (rand 3 10))))' % pa], False
    for i in range(3):   # three parameters, the atom's in each position
        ps = ['p0', 'p1', 'p2']
        ps[i] = pa
        yield 'three%d' % i, ps, ['(in %s %s)' % (pa, C)], True

def args(C, scope):
    atom, other, vec = COLS[C]
    yield 'atom', atom, True
    yield 'miss', other, True
    yield 'vec', vec, True
    yield 'col', C, True
    yield 'agg', '(first %s)' % C, True
    yield 'aggn', '(max n)', True
    yield 'row', '(+ n 1)', True
    yield 'glob', 'S', True
    yield 'novalue', '(til (count n))', True
    yield 'err', '(sum s)', True
    yield 'raise', '(raise "boom")', True
    yield 'eff', '(do (set cnt (+ cnt 1)) %s)' % atom, False
    yield 'aggeff', '(first (do (set cnt (+ cnt 1)) %s))' % C, False
    if scope == 'fn':
        yield 'local', 'z', True

CONTEXTS = {  # name: (template over X and TB, takes the twin rule)
    'alone':    ("(at (select {r: X from: TB}) 'r)", True),
    'after':    ("(at (select {n: n r: X from: TB}) 'r)", True),
    'before':   ("(at (select {r: X n: n from: TB}) 'r)", True),
    'agg':      ("(at (select {r: X m: (sum n) from: TB}) 'r)", True),
    'after-s':  ("(at (select {s: s r: X from: TB}) 'r)", True),
    'where':    ("(at (select {r: X from: TB where: (> n 1)}) 'r)", True),
    'where0':   ("(at (select {r: X from: TB where: (> n 9)}) 'r)", True),
    'where-s':  ("(at (select {r: X from: TB where: (== s 'x)}) 'r)", True),
    'where-k':  ("(at (select {r: X from: TB where: (== k 1)}) 'r)", True),
    'take':     ("(at (select {r: X from: TB take: 2}) 'r)", True),
    'under':    ("(at (select {r: (not X) m: n from: TB}) 'r)", True),
    'with-in':  ("(at (select {a: (in 'b s) r: X from: TB}) 'r)", True),
    'upd-in':   ("(at (update {a: (in 'b s) r: X from: TB}) 'r)", True),
    'fn-agg':   ("(at (select {r: (count X) m: (first s) from: TB}) 'r)", True),
    'update':   ("(at (update {r: X from: TB}) 'r)", True),
    'update-w': ("(at (update {r: X from: TB where: (> n 1)}) 'r)", True),
    'by':       ("(at (select {r: (count X) by: k from: TB}) 'r)", False),
    'where-in': ("(at (select {r: X from: TB where: (in 'x s)}) 'r)", True),
    'where-and': ("(at (select {r: X from: TB where: (and (> n 1) (not-in 'q s))}) 'r)", True),
    'where-lam': ("(at (select {r: n from: TB where: X}) 'r)", False),   # a lambda in where: keeps its answer
    'upd-wlam': ("(at (update {r: n from: TB where: X}) 'r)", False),
}
TABLES = ['t', 'P', 'E']
SESSIONS = ['plain', 'globals']
SCOPES = ['top', 'fn']

# ---- arguments that may raise: the twin evaluates an argument only where
# its parameter is read, the call every argument first.  Taken: at most one
# argument that may raise, read on every path before anything else that
# may (in_lambda_read_first in src/ops/query.c).
TOK = re.compile(r'"(?:[^"\\]|\\.)*"|[()\[\]]|[^\s()\[\]"]+')
CONST = re.compile(r"^('|[-0-9]|true$|false$)")

def parse(text):
    toks = TOK.findall(text)
    def one(i):
        if toks[i] == '(':
            out, i = [], i + 1
            while toks[i] != ')':
                x, i = one(i)
                out.append(x)
            return out, i + 1
        if toks[i] == '[':
            while toks[i] != ']':
                i += 1
            return ('const',), i + 1
        return toks[i], i + 1
    return one(0)[0]

def arg_safe(a):
    """An argument that cannot raise by its form: a constant, a bound name."""
    return a[0] in ('atom', 'miss', 'col', 'glob', 'local') or (a[0] == 'vec' and not a[1].startswith('('))

def read_first(e, p, params, bound):
    if isinstance(e, tuple):
        return 'clean'
    if isinstance(e, str):
        if e == p:
            return 'read'
        if CONST.match(e) or e.startswith('"') or e in params or e in bound:
            return 'clean'
        return 'stop'
    n = 2 if e[0] in ('if', 'and', 'or') else len(e)
    for x in e[1:n]:
        r = read_first(x, p, params, bound)
        if r != 'clean':
            return r
    return 'stop'

def raise_ok(stmt, params, al, scope, sess):
    risky = [i for i, a in enumerate(al) if not arg_safe(a)]
    if len(risky) > 1:
        return False
    if not risky:
        return True
    bound = set(COLS) | {'k', 'S'} | ({'z'} if scope == 'fn' else set()) | \
            ({'s', 'n', 'k', 'v', 'w'} if sess == 'globals' else set())
    return read_first(parse(stmt), params[risky[0]], set(params), bound) == 'read'

def subst(text, names, vals):
    """Each bare name of `names` in `text` replaced by its value, at once."""
    m = dict(zip(names, vals))
    out, i = [], 0
    tok = re.compile(r'"(?:[^"\\]|\\.)*"|\'[^\s()\[\]{}]+|[^\s()\[\]{}"]+|.', re.S)
    for t in tok.findall(text):
        out.append(m.get(t, t))
    return ''.join(out)

def body_arglists(C, scope, bname, params, second_kinds=('vec', 'col', 'eff', 'novalue', 'raise', 'err')):
    al = list(args(C, scope))
    if len(params) == 0:
        return [[]]
    if len(params) == 1:
        return [[a] for a in al]
    if len(params) == 3:
        pos = int(bname[-1])
        rest = [x for x in al if x[0] in ('novalue', 'eff', 'vec')]
        out = []
        for a in al:
            for b in rest:
                l = [b, b, b]
                l[pos] = a
                out.append(l)
        return out
    # the second argument: a vector or the column, the first any; for two
    # parameters of one name an atom, so the call answers on dev
    if bname == 'dup':
        second_kinds = ('atom', 'miss')
    return [[a, b] for a in al for b in al if b[0] in second_kinds]

def cells():
    for C in COLS:
        for scope in SCOPES:
            # parameter names: an unused name, the column's own, another column's
            for pa, pb in (('v', 'w'), (C, 'w'), ('k', 'v') if C != 'k' else ('n', 'v')):
                for bname, params, stmts, builtin in bodies(C, pa, pb):
                    if bname == 'local' and scope != 'fn':
                        continue
                    for al in body_arglists(C, scope, bname, params):
                        lam = '((fn [%s] %s)%s)' % (' '.join(params), ' '.join(stmts),
                                                    ''.join(' ' + a[1] for a in al))
                        twin = subst(stmts[-1], params, [a[1] for a in al]) if len(stmts) == 1 else None
                        if twin and '(fn ' in twin:
                            twin = None   # still a call of a lambda: no written form
                        argok = all(a[2] for a in al)
                        bodyok = builtin and len(stmts) == 1
                        # a body name a local binds (z inside the function) is not read in place
                        if bname == 'local':
                            bodyok = False
                        for ctx, (tmpl, ctx_ok) in CONTEXTS.items():
                            for tb in TABLES:
                                for sess in SESSIONS:
                                    take = argok and bodyok and ctx_ok and raise_ok(stmts[-1], params, al, scope, sess)
                                    cid = '|'.join([C, scope, pa, pb, bname, '+'.join(a[0] for a in al), ctx, tb, sess])
                                    yield dict(id=cid, spell='body', scope=scope, sess=sess, take=take,
                                               form=tmpl.replace('TB', tb).replace('X', lam),
                                               twin=tmpl.replace('TB', tb).replace('X', twin) if twin else None)

# ---- #2063: a call of a lambda written in place inside in's atom --------
def atom_bodies(C, pa):
    atom, other, vec = COLS[C]
    yield 'id',      [pa], [pa], True
    yield 'first',   [pa], ['(first %s)' % pa], True
    yield 'const',   [],   [atom], True
    yield 'if',      [pa], ['(if (> (count %s) 0) %s %s)' % (pa, pa, other)], True
    yield 'colread', [pa], ['(first %s)' % C], True
    yield 'two',     [pa, 'w'], [pa], True
    yield 'let',     [pa], ['(let w2 %s)' % pa, 'w2'], False
    yield 'effect',  [pa], ['(do (set cnt (+ cnt 10)) %s)' % pa], False
    yield 'stmts',   [pa], ['(set zz 1)', pa], False
    yield 'nested',  [pa], ['((fn [w3] w3) %s)' % pa], False
    yield 'local',   [pa], ['(first z)'], True

ATOM_PLACES = {  # where the call stands: (template over L and C, the atom of in?)
    'direct':  ('(in L C)', True),
    'notin':   ('(not-in L C)', True),
    'deep':    ('(in (first (list L)) C)', True),
    'colpos':  ('(in ATOM ((fn [w4] w4) C))', False),
    'computed': ('(in CALLEE C)', False),   # a computed head naming the lambda: not taken
}

def atom_cells():
    for C in COLS:
        atom, other, vec = COLS[C]
        for scope in SCOPES:
            for pa in ('v', C):
                for bname, params, stmts, builtin in atom_bodies(C, pa):
                    if bname == 'local' and scope != 'fn':
                        continue
                    al_all = list(args(C, scope))
                    if not params:
                        arglists = [[]]
                    elif len(params) == 1:
                        arglists = [[a] for a in al_all]
                    else:
                        arglists = [[a, b] for a in al_all for b in al_all if b[0] in ('vec', 'eff', 'novalue')]
                    for al in arglists:
                        lam = '((fn [%s] %s)%s)' % (' '.join(params), ' '.join(stmts), ''.join(' ' + a[1] for a in al))
                        body_twin = subst(stmts[-1], params, [a[1] for a in al]) if len(stmts) == 1 and '(fn ' not in stmts[-1] else None
                        argok = all(a[2] for a in al)
                        bodyok = builtin and len(stmts) == 1 and bname != 'local'
                        for place, (ptmpl, is_atom) in ATOM_PLACES.items():
                            if place == 'colpos':
                                if bname != 'id' or len(al) != 1 or al[0][0] != 'atom':
                                    continue
                                x = ptmpl.replace('ATOM', atom).replace('C', C)
                                xt = None
                            elif place == 'computed':
                                head = '(first (list (fn [%s] %s)))' % (' '.join(params), ' '.join(stmts))
                                callee = '(%s%s)' % (head, ''.join(' ' + a[1] for a in al))
                                x = ptmpl.replace('CALLEE', callee).replace(' C)', ' %s)' % C)
                                xt = None
                            else:
                                x = ptmpl.replace('L', lam).replace(' C)', ' %s)' % C)
                                xt = ptmpl.replace('L', body_twin).replace(' C)', ' %s)' % C) if body_twin else None
                            for ctx, (tmpl, ctx_ok) in CONTEXTS.items():
                                for tb in TABLES:
                                    for sess in SESSIONS:
                                        take = argok and bodyok and ctx_ok and is_atom and \
                                            raise_ok(stmts[-1], params, al, scope, sess)
                                        cid = '|'.join(['atom', C, scope, pa, bname, '+'.join(a[0] for a in al) or '-',
                                                        place, ctx, tb, sess])
                                        yield dict(id=cid, spell='atom', scope=scope, sess=sess, take=take,
                                                   form=tmpl.replace('TB', tb).replace('X', x),
                                                   twin=tmpl.replace('TB', tb).replace('X', xt) if xt else None)

# ---- #2062: the same calls made through a name or apply ------------------
def lit_atom(a):
    """An argument written as an atom: apply over two of them calls once."""
    return a[0] in ('atom', 'miss') and not a[1].startswith(('"', '['))

def named_call(way, params, stmts, al):
    """(definitions, call, taken by the class when the lambda is)."""
    ps, body = ' '.join(params), ' '.join(stmts)
    argt = ''.join(' ' + a[1] for a in al)
    lam = '(fn [%s] %s)' % (ps, body)
    if way == 'name':
        return ['(set hg %s)' % lam], '(hg%s)' % argt, True
    if way == 'returned':   # a lambda a call returns, capturing nothing: a lambda as any other
        return ['(set hg ((fn [u] %s) 0))' % lam], '(hg%s)' % argt, True
    # a closure (#2161): taken when the captures its body reads are atoms,
    # each written as its value; a vector, a list or a string keeps the call
    if way in CLOSURE_WAYS:
        val, tmpl, ok = CLOSURE_WAYS[way]
        defs, inner = [], body
        if way == 'closure-helper':
            defs, inner = ['(set hh %s)' % lam], '(hh %s)' % ps
        return defs + ['(set hg ((fn [u] (fn [%s] %s)) %s))' % (ps, tmpl % (inner, inner), val)], '(hg%s)' % argt, ok
    # a helper calling a helper (#2160): the callee is written in place in
    # the caller's twin, by name, through a lambda written in place, two
    # levels down, and through apply; mutual recursion keeps its call
    if way == 'helper2':
        return ['(set hh %s)' % lam, '(set hg (fn [%s] (hh %s)))' % (ps, ps)], '(hg%s)' % argt, True
    if way == 'helper3':
        return (['(set hh %s)' % lam, '(set hm (fn [%s] (hh %s)))' % (ps, ps), '(set hg (fn [%s] (hm %s)))' % (ps, ps)],
                '(hg%s)' % argt, True)
    if way == 'inplace-helper':
        return ['(set hh %s)' % lam], '((fn [%s] (hh %s))%s)' % (ps, ps, argt), True
    if way == 'mutual':
        rp = ' '.join(params + ['d9'])
        return (['(set hg (fn [%s] (if (> d9 0) (hm %s (- d9 1)) %s)))' % (rp, ps, body),
                 '(set hm (fn [%s] (hg %s d9)))' % (rp, ps)], '(hg%s 1)' % argt, False)
    if way == 'recur':
        rp = ' '.join(params + ['d9'])
        return (['(set hg (fn [%s] (if (> d9 0) (hg %s (- d9 1)) %s)))' % (rp, ps, body)],
                '(hg%s 1)' % argt, False)
    lits = len(al) == 2 and all(lit_atom(a) for a in al)   # al: as the hoist leaves them (apply_args)
    if way == 'apply-lit':
        return [], '(apply %s%s)' % (lam, argt), lits
    if way == 'apply-name':
        return ['(set hg %s)' % lam], '(apply hg%s)' % argt, lits
    if way == 'apply-alias':
        return ['(set hg %s)' % lam, '(set ap apply)'], '(ap hg%s)' % argt, lits
    if way == 'apply-helper':
        return ['(set hh %s)' % lam, '(set hg (fn [%s] (hh %s)))' % (ps, ps)], '(apply hg%s)' % argt, lits
    raise ValueError(way)

# the closures of #2161, a spelling of their own: way -> (the captured
# value u, the body over it, taken)
CLOSURE_WAYS = {
    'closure':        ('true', '(if u %s %s)', True),
    'closure-vec':    ('[true true]', '(if (first u) %s %s)', False),
    'closure-sym':    ("'q", "(if (== u 'q) %s %s)", True),
    'closure-list':   ('(list true 1)', '(if (first u) %s %s)', False),
    'closure-str':    ('"ab"', '(if (== (count u) 2) %s %s)', False),
    'closure-helper': ('true', '(if u %s %s)', True),
}
NAMED_WAYS = ('name', 'returned', 'helper2', 'helper3', 'inplace-helper', 'mutual', 'recur',
              'apply-lit', 'apply-name', 'apply-alias', 'apply-helper') + tuple(CLOSURE_WAYS)
# the ways of #2160, a spelling of their own
HELPER_WAYS = ('helper2', 'helper3', 'inplace-helper', 'mutual', 'apply-helper')
# the ways read over a few bodies only
FEW_WAYS = ('returned', 'helper2', 'helper3', 'inplace-helper', 'mutual', 'recur') + tuple(CLOSURE_WAYS)

def way_twin(way, t):
    """The written twin of a call whose body's twin is `t`: a closure's
    body around it, its capture written as its value."""
    if way not in CLOSURE_WAYS or t is None:
        return t
    val, tmpl, _ = CLOSURE_WAYS[way]
    return subst(tmpl, ['u'], [val]) % (t, t)

def way_stmt(way, stmt, params):
    """The statement the call's body runs, for read_first: a closure's own."""
    if way not in CLOSURE_WAYS:
        return stmt
    inner = '(hh %s)' % ' '.join(params) if way == 'closure-helper' else stmt
    return CLOSURE_WAYS[way][1] % (inner, inner)

def apply_args(C, way, al):
    """The arguments as the call reads them, and the effects run before the
    query.  A do of several forms in a builtin's argument, apply's among
    them, runs once before the query and leaves its value (dev's hoist,
    query_hoist_do_dict): (apply f 'x (do E 'x)) is (apply f 'x 'x) after E."""
    if not way.startswith('apply'):
        return al, 0
    atom = COLS[C][0]
    return [('atom', atom, True) if a[0] == 'eff' else a for a in al], sum(a[0] == 'eff' for a in al)

def named_cells():
    for C in COLS:
        atom, other, vec = COLS[C]
        for scope in SCOPES:
            for pa, pb in (('v', 'w'), (C, 'w')):
                # a body calling in
                for bname, params, stmts, builtin in bodies(C, pa, pb):
                    if bname == 'local' and scope != 'fn':
                        continue
                    for way in NAMED_WAYS:
                        if way.startswith('apply') != (len(params) == 2):
                            continue
                        if way.startswith('apply') and pa != 'v':
                            continue   # a parameter named as the column: the body spelling has it
                        if way in FEW_WAYS and bname not in ('in', 'notin', 'two', 'zero'):
                            continue
                        kinds = ('miss', 'vec', 'eff', 'novalue') if way.startswith('apply') else \
                            ('vec', 'col', 'eff', 'novalue', 'raise', 'err')
                        for wal in body_arglists(C, scope, bname, params, kinds):
                            al, neff = apply_args(C, way, wal)
                            pre, x, _ = named_call(way, params, stmts, wal)
                            wayok = named_call(way, params, stmts, al)[2]
                            twin = way_twin(way, subst(stmts[-1], params, [a[1] for a in al]) if len(stmts) == 1 else None)
                            if twin and '(fn ' in twin:
                                twin = None
                            bodyok = builtin and len(stmts) == 1 and bname != 'local'
                            yield from named_ctx(['named', 'body', C, scope, pa, pb, bname, way,
                                                  '+'.join(a[0] for a in wal) or '-'],
                                                 scope, pre, x, twin, all(a[2] for a in al) and bodyok and wayok,
                                                 (way_stmt(way, stmts[-1], params), params, al), neff, way)
                # inside in's atom
                if pb != 'w':
                    continue
                for bname, params, stmts, builtin in atom_bodies(C, pa):
                    if bname == 'local' and scope != 'fn':
                        continue
                    for way in NAMED_WAYS:
                        if way.startswith('apply') != (len(params) == 2):
                            continue
                        if way.startswith('apply') and pa != 'v':
                            continue
                        if way in FEW_WAYS and bname not in ('id', 'first', 'const'):
                            continue   # ways not taken: a few bodies
                        kinds = ('miss', 'vec', 'eff', 'novalue')
                        for wal in body_arglists(C, scope, bname, params, kinds):
                            al, neff = apply_args(C, way, wal)
                            pre, call, _ = named_call(way, params, stmts, wal)
                            wayok = named_call(way, params, stmts, al)[2]
                            bt = way_twin(way, subst(stmts[-1], params, [a[1] for a in al]) if len(stmts) == 1 and '(fn ' not in stmts[-1] else None)
                            bodyok = builtin and len(stmts) == 1 and bname != 'local'
                            for place in ('direct', 'notin'):
                                ptmpl = ATOM_PLACES[place][0]
                                x = ptmpl.replace('L', call).replace(' C)', ' %s)' % C)
                                xt = ptmpl.replace('L', bt).replace(' C)', ' %s)' % C) if bt else None
                                yield from named_ctx(['named', 'atom', C, scope, pa, bname, way, place,
                                                      '+'.join(a[0] for a in wal) or '-'],
                                                     scope, pre, x, xt, all(a[2] for a in al) and bodyok and wayok,
                                                     (way_stmt(way, stmts[-1], params), params, al), neff, way)

def named_ctx(idp, scope, pre, x, xt, ok, rk, neff=0, way=None):
    """The cells of one call in every context; `neff` effects the hoist runs
    before the query, which the twin runs first."""
    stmt, params, al = rk
    spell = 'helper' if way in HELPER_WAYS else 'closure' if way in CLOSURE_WAYS else 'named'
    for ctx, (tmpl, ctx_ok) in CONTEXTS.items():
        for tb in TABLES:
            for sess in SESSIONS:
                take = ok and ctx_ok and raise_ok(stmt, params, al, scope, sess)
                yield dict(id='|'.join(idp + [ctx, tb, sess]), spell=spell, scope=scope, sess=sess,
                           take=take, pre=pre,
                           form=tmpl.replace('TB', tb).replace('X', x),
                           twin=hoisted(tmpl.replace('TB', tb).replace('X', xt), neff) if xt else None)

def hoisted(q, neff):
    return '(do (set cnt (+ cnt %d)) %s)' % (neff, q) if neff else q

def probe(q, scope):
    body = '(do (set cnt 0) (set RR %s) (format "%%" (list RR cnt)))' % q
    return "((fn [z] %s) ['x 'b])" % body if scope == 'fn' else body

# An error as its class, a raised value as itself: what an emitted cell
# compares of each side.
ERRCLASS = "(set errclass (fn [e] (if (== (type e) 'DICT) (at e 'code) e)))\n"

def eq_probe(q, scope):
    body = '(do (set cnt 0) (set RR (try %s errclass)) (format "%%" (list RR cnt)))' % q
    return "((fn [z] %s) ['x 'b])" % body if scope == 'fn' else body

def run(binary, cs, root, gap=''):
    """Answers of `binary` for the forms and twins of the cells `cs`, by
    session, in their order; `gap` is run before each cell."""
    res = {}
    for sess in SESSIONS:
        lines = [SETUP.replace('ROOT', root)]
        if sess == 'globals':
            lines.append(GLOBALS)
        keys = []
        for c in cs:
            if c['sess'] != sess:
                continue
            for kind in ('form', 'twin'):
                if not c[kind]:
                    continue
                keys.append((c['id'], kind, len(c.get('pre') or [])))
                pre = ''.join(d + '\n' for d in c.get('pre') or [])   # one line of output each
                lines.append('%s"@@%d"\n%s%s\ncnt\n"@@e"\n' % (gap, len(keys) - 1, pre, probe(c[kind], c['scope'])))
        out = subprocess.run([binary], input=''.join(lines), capture_output=True, text=True).stdout
        chunks = re.split(r'^"@@(\d+)"$', out, flags=re.M)
        for i in range(1, len(chunks), 2):
            body = [l for l in chunks[i + 1].split('"@@e"')[0].strip().split('\n') if l]
            cid, kind, npre = keys[int(chunks[i])]
            body = body[npre:]
            val, count = body[0] if body else '?', body[-1] if body else '?'
            res[(cid, kind)] = answer(val, count)
    return res

ERR = re.compile(r'(?:error|\u00d7 Error): ([a-z_]+)')

def answer(val, count):
    """An answer as kept: an error by its class (the REPL prints two styles)."""
    m = ERR.match(val)
    return ('err', m.group(1), count) if m else ('val', val, count)

def load(d):
    import json
    with open(os.path.join(d, 'answers.json')) as f:
        return {tuple(k.split('\t')): answer(v[1], v[2]) if v[0] == 'val' else tuple(v)
                for k, v in json.load(f).items()}

def save(d, res):
    import json
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, 'answers.json'), 'w') as f:
        json.dump({'\t'.join(k): list(v) for k, v in res.items()}, f)

# Three histories for the same cells: in order, reversed, and with a query
# that leaves state behind run before each.  The base build's answer to a
# call the rule does not take, over a where: that keeps no row, reads state
# an earlier query left (a base bug, not this rule's): it changes with what
# ran before.  A cell that differs from the base answer in the long run is
# held to answer as the base build does under each of these histories.
GAP = "(set GG (count (at (select {r: s from: P where: (> n 1)}) 'r)))\n(try (raise \"boom\") (fn [e] e))\n"


def histories(binary, cs, root):
    return [run(binary, cs, root), run(binary, cs[::-1], root), run(binary, cs, root, GAP)]

def expect(c, base):
    return base.get((c['id'], 'twin' if c['take'] else 'form'))

def all_cells():
    yield from cells()
    yield from atom_cells()
    yield from named_cells()

def main():
    spell = None   # --spell=body (#2054), atom (#2063), named (#2062), helper (#2160) or closure (#2161); all when absent
    for a in [a for a in sys.argv if a.startswith('--spell=')]:
        spell = a.split('=', 1)[1]
        sys.argv.remove(a)
    cmd = sys.argv[1]
    cs = [c for c in all_cells() if not spell or c['spell'] == spell]
    if cmd == 'run':
        root = os.path.join(sys.argv[3], 'parted')
        save(sys.argv[3], run(sys.argv[2], cs, root))
        print(len(cs), 'cells')
    elif cmd == 'check':
        base = load(sys.argv[2])
        fix = run(sys.argv[3], cs, os.path.join(sys.argv[2], 'parted-fix'))
        bad = written = unstable = 0
        taken = 0
        odd = [c for c in cs if expect(c, base) != fix.get((c['id'], 'form'))]
        hist = set()
        if odd and len(sys.argv) > 4:
            # the cells that differ, under the same three histories on both builds
            hb = histories(sys.argv[4], odd, os.path.join(sys.argv[2], 'parted-hist'))
            hf = histories(sys.argv[3], odd, os.path.join(sys.argv[2], 'parted-hist'))
            for c in odd:
                k = (c['id'], 'twin' if c['take'] else 'form')
                seen = {base.get(k)} | {h.get(k) for h in hb}
                if all(b.get(k) == f.get((c['id'], 'form')) for b, f in zip(hb, hf)):
                    hist.add(c['id'])
                    print('HISTORY', c['id'], '\n  form:', c['form'], '\n  base answers:', sorted(map(str, seen)))
        for c in cs:
            want, got = expect(c, base), fix.get((c['id'], 'form'))
            taken += c['take']
            if c['id'] in hist:
                unstable += 1
                continue
            if want != got:
                bad += 1
                print('THIRD' if got not in (base.get((c['id'], 'form')), base.get((c['id'], 'twin'))) else 'OTHER',
                      c['id'], '\n  form:', c['form'], '\n  want:', want, '\n  got: ', got,
                      '\n  base:', base.get((c['id'], 'form')))
            if c['twin'] and fix.get((c['id'], 'twin')) != base.get((c['id'], 'twin')):
                written += 1
                print('WRITTEN', c['id'], c['twin'], base.get((c['id'], 'twin')), fix.get((c['id'], 'twin')))
        print('%d cells, %d taken, %d not as expected, %d written forms changed, '
              '%d whose base answer depends on what ran before, as the build\'s does' % (len(cs), taken, bad, written, unstable))
        sys.exit(1 if bad or written else 0)
    elif cmd == 'emit':
        # The taken cells only, each written as the equality of the form and
        # its twin, both evaluated in the same run: the file pins no answer
        # of any build, so a change of dev's answer to a shape moves both
        # sides alike.  The cells the class keeps answer as dev; dev's own
        # tests hold those answers, and issue_2054.rfl, issue_2063.rfl and
        # issue_2062.rfl a few by hand.
        n = int(sys.argv[3]) if len(sys.argv) > 3 else 2000
        pick = sorted((c for c in cs if c['take']),
                      key=lambda c: hashlib.sha1(c['id'].encode()).hexdigest())[:n]
        pick.sort(key=lambda c: (SESSIONS.index(c['sess']), c['id']))
        name = os.path.splitext(os.path.basename(sys.argv[2]))[0]
        root = '/tmp/rfl_' + name
        out = [';; generated by test/gen/in_twin_product.py: do not edit\n',
               ';; @requires: posix  (a parted fixture under /tmp, removed by a shell)\n',
               ';; %d taken cells of the product, chosen by a fixed hash of their ids,\n' % len(pick),
               ';; each the query with the lambda against the query written with its\n',
               ';; twin, evaluated here: value, effect count and error class.\n',
               ';; Regenerate with: python3 test/gen/in_twin_product.py%s emit\n'
               % (' --spell=' + spell if spell else ''),
               ';;   test/rfl/regress/%s.rfl %d\n' % (name, n)]
        out.append(ERRCLASS)
        sess = None
        for c in pick:
            assert c['twin'], c['id']
            if c['sess'] != sess:
                sess = c['sess']
                out.append(SETUP.replace('ROOT', root))
                if sess == 'globals':
                    out.append(GLOBALS)
            out.append(';; %s\n' % c['id'])
            out.extend(d + '\n' for d in c.get('pre') or [])
            out.append('%s -- %s\n' % (eq_probe(c['form'], c['scope']), eq_probe(c['twin'], c['scope'])))
        out.append('(.sys.exec "rm -rf %s") -- 0\n' % root)
        with open(sys.argv[2], 'w') as f:
            f.write(''.join(out))
        print(len(pick), 'cells written')

if __name__ == '__main__':
    main()
