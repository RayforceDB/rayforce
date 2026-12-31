#!/usr/bin/env python3
"""Check files written by `.parquet.write` with independent readers (#1954).

Each case builds a table in Rayforce from exact bytes, writes it with
`.parquet.write`, then reads the file back with every available reader:

  rayforce     `.parquet.read`, its columns returned through `ser` (exact bits)
  oracle       a reference SQL CLI executable (`--oracle`, no default): run
               as `EXE -json -c SQL`, it must read Parquet through
               read_parquet, parquet_schema, parquet_metadata,
               parquet_file_metadata and parquet_kv_metadata
  page-reader  the binary built from scripts/parquet-writer-interop/
               (`--page-reader`; build it with
                `cargo build --release --manifest-path scripts/parquet-writer-interop/Cargo.toml`)

Each reader is checked on its own against the expectation written here, not
against another reader: column names and order, types and nullability, row
count, the exact null positions, and the values (integers as decimal text,
doubles as IEEE-754 bit patterns, byte arrays as bytes). Nothing goes
through CSV, which cannot tell NULL from "". The oracle and the page reader
also check the metadata: UNCOMPRESSED, PLAIN values with RLE levels, no
dictionary page, no statistics, page or column indexes, Bloom filters or
key_value_metadata, and a file num_rows equal to the sum of its row groups.
Only the page reader exposes page headers, so only it checks that every page
is a DATA_PAGE (V1).

A reader that is not installed is reported UNAVAILABLE, never as a pass.
Exit status: 1 when a check failed, 2 when a reader was unavailable and
--require-all was given, else 0. No Python packages are required; this is
development tooling, kept out of the default build and of CI.
"""
import argparse
import json
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

I64_MIN = -2**63
I64_MAX = 2**63 - 1


def f64(bits):
    return struct.unpack('<d', struct.pack('<Q', bits))[0]


def bits(x):
    return struct.unpack('<Q', struct.pack('<d', x))[0]


def utf8_ok(b):
    try:
        b.decode('utf-8', 'strict')   # rejects overlongs, surrogates, > U+10FFFF
        return True
    except UnicodeDecodeError:
        return False


# ----- what a cell is expected to read as -----

def expected(kind, cells):
    """Python cells -> expected readback: None for a null, else int / f64 bits / bytes."""
    out = []
    for v in cells:
        if kind == 'i64':
            out.append(None if v == I64_MIN else v)
        elif kind == 'f64':
            b = v if isinstance(v, int) else bits(v)
            x = f64(b)
            out.append(None if math.isnan(x) or math.isinf(x) else b)
        else:
            out.append(None if v == b'' else v)
    return out


# ----- Rayforce serialization of one vector (the `de` input) -----

def ser_vec(kind, cells):
    if kind == 'i64':
        body = struct.pack('<bBq', 5, 0, len(cells)) + b''.join(struct.pack('<q', v) for v in cells)
    elif kind == 'f64':
        body = struct.pack('<bBq', 7, 0, len(cells)) + b''.join(
            struct.pack('<Q', v if isinstance(v, int) else bits(v)) for v in cells)
    else:
        body = struct.pack('<bBq', 13, 0, len(cells)) + b''.join(struct.pack('<q', len(v)) + v for v in cells)
    return b'\xfa\xde\xfa\xce' + struct.pack('<IQ', 4, len(body)) + body


def de_vec(data):
    """Parse `ser` output of an I64/F64/STR vector (Rayforce's own readback)."""
    if data[:4] != b'\xfa\xde\xfa\xce':
        raise RuntimeError('rayforce: unexpected serialization header')
    p = data[16:]
    t, _attrs, n = struct.unpack_from('<bBq', p)
    p = p[10:]
    if t == 5:
        return 'I64', list(struct.unpack_from(f'<{n}q', p))
    if t == 7:
        return 'F64', list(struct.unpack_from(f'<{n}Q', p))
    if t == 13:
        out, off = [], 0
        for _ in range(n):
            (ln,) = struct.unpack_from('<q', p, off); off += 8
            out.append(p[off:off+ln]); off += ln
        return 'STR', out
    raise RuntimeError(f'rayforce: unexpected column type {t}')


# ----- the cases -----

def cases():
    nan_patterns = [0x7ff8000000000000, 0xfff8000000000000, 0x7ff8000000000123,
                    0x7ff0000000000001, 0x7ff4000000000000, 0x7fffffffffffffff,
                    0xfff0000000000001, 0xffffffffffffffff]
    good = [b'hello', '¢€\U0001f30d'.encode(), b'a\x00b', 'é'.encode(),
            b'\xf4\x8f\xbf\xbf']                                  # U+10FFFF: valid
    bad = [b'\x80', b'\xc0\x80', b'\xe0\x80\x80', b'\xed\xa0\x80', b'\xf4\x90\x80\x80',
           b'\xf5\x80\x80\x80', b'\xe2\x82', b'\xe2x\x80']        # generate.py's invalid strings
    out = [
        ('zero-rows', {}, [('i', 'i64', []), ('f', 'f64', []), ('s', 'str', [])]),
        ('all-null', {}, [('i', 'i64', [I64_MIN]*5), ('f', 'f64', [f64(0x7ff8000000000000)]*5),
                          ('s', 'str', [b'']*5)]),
        ('mixed-nulls', {}, [
            ('i', 'i64', [I64_MIN, 1, 2, I64_MIN, 4, 5, I64_MIN]),
            ('f', 'f64', [0.5, float('nan'), float('nan'), 3.5, 4.5, 5.5, 6.5]),
            ('s', 'str', [b'a', b'b', b'c', b'd', b'e', b'', b'g'])]),
        ('null-beside-empty', {}, [('s', 'str', [b'a', b'', b'b', b''])]),
        ('int-extremes', {}, [('i', 'i64', [I64_MIN, I64_MIN+1, -1, 0, 1, I64_MAX])]),
        ('floats', {}, [('f', 'f64', [-0.0, 0.0, 5e-324, 2.2250738585072014e-308,
                                      1.7976931348623157e308, -1.7976931348623157e308, 1/3])]),
        ('nan-patterns', {}, [('f', 'f64', sum(([float(k), p] for k, p in enumerate(nan_patterns)), [])
                                + [float('inf'), float('-inf'), 9.0])]),
        ('time-looking-i64', {}, [('i', 'i64', [0, 946684800000000000])]),
        ('utf8-valid', {}, [('s', 'str', good)]),
    ]
    for k, b in enumerate(bad):
        out.append((f'utf8-invalid-{k}', {}, [('s', 'str', good + [b])]))
    R, P, k = 6, 3, 3
    for n in (R*k - 1, R*k, R*k + 1):
        # nulls at r % 3 in {0, 2}: the rows on both sides of every page and
        # row-group boundary (both fall on multiples of 3) are null
        null = [r % 3 != 1 for r in range(n)]
        out.append((f'boundaries-{n}', {'rows': R, 'page': P}, [
            ('i', 'i64', [I64_MIN if null[r] else r*10 for r in range(n)]),
            ('f', 'f64', [float('nan') if null[r] else r + 0.25 for r in range(n)]),
            ('s', 'str', [b'' if null[r] else f'row{r}'.encode() for r in range(n)])]))
    return out


# ----- readers -----

def run_rayforce(rayforce, tmp, name, opts, cols):
    """Write the case with Rayforce; return its own readback {name: (type, cells)}."""
    for c, kind, cells in cols:
        (tmp/f'{name}.{c}.in').write_bytes(ser_vec(kind, cells))
    f = tmp/f'{name}.parquet'
    opt = ' {' + ' '.join(f'{k}: {v}' for k, v in opts.items()) + '}' if opts else ''
    load = ' '.join(f'(de (read-bytes {json.dumps(str(tmp/f"{name}.{c}.in"))}))' for c, _, _ in cols)
    names = ' '.join(c for c, _, _ in cols)
    dump = '\n'.join(f'(write-bytes {json.dumps(str(tmp/f"{name}.{c}.out"))} (ser (at r \'{c})))' for c, _, _ in cols)
    script = tmp/f'{name}.rfl'
    script.write_text(f'''(set t (table [{names}] (list {load})))
(.parquet.write t {json.dumps(str(f))}{opt})
(set r (.parquet.read {json.dumps(str(f))}))
(write-bytes {json.dumps(str(tmp/f"{name}.names"))} (ser (as 'STR (key r))))
{dump}
(exit 0)
''')
    p = subprocess.run([str(rayforce), str(script)], capture_output=True, text=True)
    if p.returncode != 0 or not f.exists():
        raise RuntimeError(f'rayforce failed to write {name}: {p.stdout}{p.stderr}')
    _, names_read = de_vec((tmp/f'{name}.names').read_bytes())
    got = {}
    for c in names_read:
        got[c.decode()] = de_vec((tmp/f'{name}.{c.decode()}.out').read_bytes())
    return f, [c.decode() for c in names_read], got


def check_rayforce(names_read, got, cols):
    errs = []
    if names_read != [c for c, _, _ in cols]:
        errs.append(f'columns {names_read}')
        return errs
    for c, kind, cells in cols:
        t, vals = got[c]
        want_t = {'i64': 'I64', 'f64': 'F64', 'str': 'STR'}[kind]
        if t != want_t:
            errs.append(f'{c}: type {t}, expected {want_t}')
            continue
        norm = []
        for v in vals:
            if t == 'I64': norm.append(None if v == I64_MIN else v)
            elif t == 'F64': norm.append(None if math.isnan(f64(v)) else v)
            else: norm.append(None if v == b'' else v)
        errs += compare(c, norm, expected(kind, cells))
    return errs


def compare(c, got, want):
    errs = []
    if len(got) != len(want):
        return [f'{c}: {len(got)} rows, expected {len(want)}']
    gn = [i for i, v in enumerate(got) if v is None]
    wn = [i for i, v in enumerate(want) if v is None]
    if gn != wn:
        errs.append(f'{c}: null rows {gn}, expected {wn}')
    for i, (g, w) in enumerate(zip(got, want)):
        if g is not None and w is not None and g != w:
            errs.append(f'{c}: row {i} is {g!r}, expected {w!r}')
            break
    return errs


def check_page_reader(exe, f, opts, cols):
    p = subprocess.run([exe, str(f)], capture_output=True, text=True)
    if p.returncode != 0:
        return [f'page-reader failed: {p.stderr.strip()}']
    d = json.loads(p.stdout)
    errs = []
    names = [x['name'] for x in d['arrow_fields']]
    if names != [c for c, _, _ in cols]:
        return [f'columns {names}']
    for (c, kind, cells), af, pc in zip(cols, d['arrow_fields'], d['parquet_columns']):
        label = kind == 'str' and all(utf8_ok(v) for v in cells if v)
        want_t = {'i64': 'Int64', 'f64': 'Float64'}.get(kind, 'Utf8' if label else 'Binary')
        want_p = {'i64': 'INT64', 'f64': 'DOUBLE', 'str': 'BYTE_ARRAY'}[kind]
        if af['type'] != want_t or not af['nullable']:
            errs.append(f'{c}: arrow type {af["type"]} nullable={af["nullable"]}, expected {want_t} nullable')
        if pc['physical'] != want_p or pc['repetition'] != 'OPTIONAL' or pc['max_rep_level'] != 0:
            errs.append(f'{c}: parquet {pc["physical"]} {pc["repetition"]}, expected {want_p} OPTIONAL')
        want_label = ('String', 'UTF8') if label else (None, 'NONE')
        if (pc['logical'], pc['converted']) != want_label:
            errs.append(f'{c}: annotation {pc["logical"]}/{pc["converted"]}, expected {want_label}')
    for (c, kind, cells), vals in zip(cols, d['values']):
        got = []
        for v in vals:
            if v is None: got.append(None)
            elif kind == 'i64': got.append(int(v))
            elif kind == 'f64': got.append(int(v, 16))
            else: got.append(bytes.fromhex(v))
        errs += compare(c, got, expected(kind, cells))
    errs += check_meta_arrow(d, opts, cols)
    return errs


def want_groups(opts, cols):
    n = len(cols[0][2])
    R = opts.get('rows', 1048576)
    return [min(R, n - g) for g in range(0, n, R)]


def check_meta_arrow(d, opts, cols):
    errs = []
    groups = [g['num_rows'] for g in d['row_groups']]
    if d['num_rows'] != sum(groups):
        errs.append(f'num_rows {d["num_rows"]} != sum of row groups {sum(groups)}')
    if groups != want_groups(opts, cols):
        errs.append(f'row groups {groups}, expected {want_groups(opts, cols)}')
    if d['key_value_metadata']:
        errs.append('key_value_metadata present')
    P = opts.get('page', 65536)
    for g, rg in enumerate(d['row_groups']):
        for cc in rg['columns']:
            where = f'group {g} column {cc["path"]}'
            if cc['codec'] != 'UNCOMPRESSED' or cc['compressed_size'] != cc['uncompressed_size']:
                errs.append(f'{where}: codec {cc["codec"]}')
            if sorted(cc['encodings']) != ['PLAIN', 'RLE']:
                errs.append(f'{where}: encodings {cc["encodings"]}')
            for k in ('dictionary_page_offset', 'column_index_offset', 'offset_index_offset', 'bloom_filter_offset'):
                if cc[k] is not None: errs.append(f'{where}: {k} {cc[k]}')
            if cc['statistics']: errs.append(f'{where}: statistics present')
            if cc['num_values'] != rg['num_rows']:
                errs.append(f'{where}: num_values {cc["num_values"]} != rows {rg["num_rows"]}')
            pv = 0
            for pg in cc['pages']:
                if pg['type'] != 'DATA_PAGE' or pg['encoding'] != 'PLAIN' or pg['def_level_encoding'] != 'RLE' or pg['statistics']:
                    errs.append(f'{where}: page {pg}')
                if pg.get('num_values', 0) > P: errs.append(f'{where}: page of {pg["num_values"]} rows > {P}')
                pv += pg.get('num_values', 0)
            if pv != rg['num_rows']:
                errs.append(f'{where}: pages hold {pv} values (nulls included), expected {rg["num_rows"]}')
            if 'page' in opts and rg['num_rows'] > P and len(cc['pages']) < 2:
                errs.append(f'{where}: expected several pages')
    return errs


def oracle_sql(exe, sql):
    env = {k: v for k, v in os.environ.items() if k != 'AI_AGENT'}
    p = subprocess.run([exe, '-json', '-c', sql], capture_output=True, text=True, env=env)
    if p.returncode != 0:
        raise RuntimeError(p.stderr.strip() or p.stdout.strip())
    s = p.stdout.strip()
    return json.loads(s) if s else []


def check_oracle(exe, f, opts, cols):
    q = "'" + str(f).replace("'", "''") + "'"
    errs = []
    try:
        desc = oracle_sql(exe, f'DESCRIBE SELECT * FROM read_parquet({q})')
        schema = [r for r in oracle_sql(exe, f'SELECT * FROM parquet_schema({q})') if r['type'] is not None]
        names = [r['column_name'] for r in desc]
        if names != [c for c, _, _ in cols]:
            return [f'columns {names}']
        for (c, kind, cells), r, s in zip(cols, desc, schema):
            label = kind == 'str' and all(utf8_ok(v) for v in cells if v)
            want = {'i64': 'BIGINT', 'f64': 'DOUBLE'}.get(kind, 'VARCHAR' if label else 'BLOB')
            if r['column_type'] != want or r['null'] != 'YES':
                errs.append(f'{c}: oracle type {r["column_type"]} null={r["null"]}, expected {want} YES')
            want_p = {'i64': 'INT64', 'f64': 'DOUBLE', 'str': 'BYTE_ARRAY'}[kind]
            if s['type'] != want_p or s['repetition_type'] != 'OPTIONAL':
                errs.append(f'{c}: parquet {s["type"]} {s["repetition_type"]}')
            has_label = s['converted_type'] == 'UTF8' or bool(s['logical_type'])
            if has_label != label:
                errs.append(f'{c}: annotation {s["converted_type"]}/{s["logical_type"]}, expected labelled={label}')
            expr = {'i64': f'CAST("{c}" AS VARCHAR)',
                    'f64': f'CAST("{c}" AS VARCHAR)',
                    'str': f'hex("{c}")'}[kind]
            rows = oracle_sql(exe, f'SELECT {expr} AS v, "{c}" IS NULL AS n FROM read_parquet({q}, file_row_number = true) ORDER BY file_row_number')
            got = []
            for row in rows:
                if row['n']: got.append(None)
                elif kind == 'i64': got.append(int(row['v']))
                elif kind == 'f64': got.append(bits(float(row['v'])))
                else: got.append(bytes.fromhex(row['v']))
            errs += compare(c, got, expected(kind, cells))
        # key_value_metadata is a MAP(BLOB, BLOB); the oracle's JSON output
        # renders an empty map as the string "{}" in some versions, which is
        # truthy in Python. Count the entries in SQL instead (cast to BIGINT:
        # some versions render the UBIGINT cardinality as a JSON string).
        meta = oracle_sql(exe, f'SELECT *, CAST(cardinality(key_value_metadata) AS BIGINT) AS kv_entries '
                         f'FROM parquet_metadata({q})')
        fm = oracle_sql(exe, f'SELECT * FROM parquet_file_metadata({q})')[0]
        kv = oracle_sql(exe, f'SELECT * FROM parquet_kv_metadata({q})')
        if kv: errs.append(f'key_value_metadata {kv}')
        groups = {}
        for m in meta:
            groups[m['row_group_id']] = m['row_group_num_rows']
            where = f'group {m["row_group_id"]} column {m["path_in_schema"]}'
            if m['compression'] != 'UNCOMPRESSED' or m['total_compressed_size'] != m['total_uncompressed_size']:
                errs.append(f'{where}: compression {m["compression"]}')
            if sorted(e.strip() for e in m['encodings'].split(',')) != ['PLAIN', 'RLE']:
                errs.append(f'{where}: encodings {m["encodings"]}')
            for k in ('dictionary_page_offset', 'index_page_offset', 'bloom_filter_offset',
                      'column_index_offset', 'offset_index_offset', 'stats_min', 'stats_max',
                      'stats_null_count', 'stats_distinct_count', 'stats_min_value', 'stats_max_value'):
                if m.get(k) is not None: errs.append(f'{where}: {k} {m[k]}')
            if int(m['kv_entries']) != 0: errs.append(f'{where}: key_value_metadata {m["key_value_metadata"]}')
            if m['num_values'] != m['row_group_num_rows']:
                errs.append(f'{where}: num_values {m["num_values"]}')
        g = [groups[k] for k in sorted(groups)]
        if fm['num_rows'] != sum(g) or fm['num_row_groups'] != len(g):
            errs.append(f'file num_rows {fm["num_rows"]} / {fm["num_row_groups"]} groups vs {g}')
        if g != want_groups(opts, cols):
            errs.append(f'row groups {g}, expected {want_groups(opts, cols)}')
    except RuntimeError as e:
        errs.append(f'oracle failed: {e}')
    return errs


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--rayforce', type=Path, default=Path('./rayforce'))
    ap.add_argument('--oracle', default=None, help='reference SQL CLI executable')
    ap.add_argument('--page-reader', default=None, help='binary built from scripts/parquet-writer-interop/')
    ap.add_argument('--require-all', action='store_true', help='exit 2 when a reader is unavailable')
    ap.add_argument('--keep', type=Path, help='keep the written files in this directory')
    a = ap.parse_args()
    rayforce = a.rayforce.resolve()
    if not rayforce.exists():
        sys.exit(f'no rayforce binary at {rayforce}')
    oracle = shutil.which(a.oracle) if a.oracle else None
    page_reader = shutil.which(a.page_reader) if a.page_reader else None
    if not page_reader:
        guess = Path(__file__).resolve().parent/'parquet-writer-interop'/'target'/'release'/'parquet-writer-interop'
        page_reader = str(guess) if guess.exists() else None
    readers = {'rayforce': str(rayforce), 'oracle': oracle, 'page-reader': page_reader}
    failed = unavailable = False
    results = []
    with tempfile.TemporaryDirectory(prefix='rayforce-parquet-interop-') as t:
        tmp = a.keep.resolve() if a.keep else Path(t)
        tmp.mkdir(parents=True, exist_ok=True)
        for name, opts, cols in cases():
            f, names_read, got = run_rayforce(rayforce, tmp, name, opts, cols)
            for reader, exe in readers.items():
                if not exe:
                    status, errs = 'UNAVAILABLE', []
                    unavailable = True
                else:
                    if reader == 'rayforce': errs = check_rayforce(names_read, got, cols)
                    elif reader == 'oracle': errs = check_oracle(exe, f, opts, cols)
                    else: errs = check_page_reader(exe, f, opts, cols)
                    status = 'FAIL' if errs else 'PASS'
                    failed |= bool(errs)
                results.append({'case': name, 'reader': reader, 'status': status, 'errors': errs})
                print(f'{status:<11} {reader:<11} {name}' + ''.join(f'\n    {e}' for e in errs))
    counts = {}
    for r in results:
        counts.setdefault(r['reader'], {}).setdefault(r['status'], 0)
        counts[r['reader']][r['status']] += 1
    print(json.dumps({'readers': {k: v or None for k, v in readers.items()}, 'summary': counts}, indent=2))
    if failed: sys.exit(1)
    if unavailable and a.require_all: sys.exit(2)


if __name__ == '__main__':
    main()
