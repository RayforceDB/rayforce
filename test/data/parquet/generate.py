#!/usr/bin/env python3
"""Rebuild small Parquet fixtures using Python's standard library only.

Independent format writer for reader tests: no Arrow/Thrift/Snappy libraries.
Not installed, linked, or invoked by Rayforce or the normal test suite.
"""
import struct
from pathlib import Path

STOP, TRUE, FALSE, BYTE, I16, I32, I64, DOUBLE, BINARY, LIST, SET, MAP, STRUCT = range(13)

def var(n):
    out = bytearray()
    while n > 127:
        out.append((n & 127) | 128)
        n >>= 7
    return bytes(out + bytes([n]))

def value(t, v):
    if t in (TRUE, FALSE): return b''
    if t == BYTE: return bytes([v & 255])
    if t in (I16, I32, I64): return var((v << 1) ^ (v >> 63))
    if t == BINARY:
        v = v.encode() if isinstance(v, str) else v
        return var(len(v)) + v
    if t == LIST:
        et, items = v
        h = bytes([(min(len(items), 15) << 4) | et])
        return h + (var(len(items)) if len(items) >= 15 else b'') + b''.join(bytes([TRUE if x else FALSE]) if et == TRUE else value(et, x) for x in items)
    if t == STRUCT:
        out, last = b'', 0
        for fid, ft, fv in v:
            d = fid-last
            out += bytes([(d << 4) | ft]) if 0 < d < 16 else bytes([ft]) + value(I16, fid)
            out += value(ft, fv)
            last = fid
        return out + b'\0'
    raise ValueError(t)

def fields(items): return value(STRUCT, items)

def snappy(data):
    """Literal-only valid block; back references are covered by C codec tests."""
    if not data: return b'\0'
    n = len(data)-1
    if n < 60: tag = bytes([n << 2])
    else:
        nb = max(1, (n.bit_length()+7)//8)
        tag = bytes([(59+nb) << 2]) + n.to_bytes(nb, 'little')
    return var(len(data)) + tag + data

def lz4(data):
    """Literal-only valid LZ4 block; matches are covered by C codec tests."""
    n = len(data)
    if n < 15: return bytes([n << 4]) + data
    r = n - 15
    return bytes([0xF0]) + b'\xff' * (r // 255) + bytes([r % 255]) + data

def lz4_hadoop(data):
    """Hadoop's framing of one block: big-endian uncompressed, compressed sizes."""
    block = lz4(data)
    return len(data).to_bytes(4, 'big') + len(block).to_bytes(4, 'big') + block

# Parquet CompressionCodec: 1 Snappy, 5 LZ4 (Hadoop framing), 7 LZ4_RAW.
COMPRESS = {1: snappy, 5: lz4_hadoop, 7: lz4}
def lz4_hadoop_multi(data):
    """One frame of two chunks: the uncompressed size, then two [compressed size][chunk] pairs."""
    h = len(data)//2
    out = len(data).to_bytes(4, 'big')
    for part in (data[:h], data[h:]):
        block = lz4(part)
        out += len(block).to_bytes(4, 'big') + block
    return out
MULTI5 = False  # write two-chunk frames under codec 5 (the reader refuses them)
RAW5 = False   # write the raw block under codec 5, as some writers do

def rle(values, width):
    return b''.join(var(2) + x.to_bytes((width+7)//8, 'little') for x in values)

def packed(values, width):
    if not values: return b''
    padded = values + [0] * (-len(values) % 8)
    bits = sum(v << (i*width) for i,v in enumerate(padded))
    return var((len(padded)//8)*2+1) + bits.to_bytes(len(padded)*width//8, 'little')

def plain(pt, values):
    if pt == 0: return bytes(sum(bool(x) << j for j,x in enumerate(values[i:i+8])) for i in range(0,len(values),8))
    if pt == 6:
        encoded = [x if isinstance(x,bytes) else x.encode() for x in values]
        return b''.join(struct.pack('<I',len(x))+x for x in encoded)
    if pt in (3, 7): return b''.join(values)   # INT96 and FIXED_LEN_BYTE_ARRAY: no length prefix
    return struct.pack('<'+{1:'i',2:'q',4:'f',5:'d'}[pt]*len(values), *values)

def integer_hash(x, width):
    mask=(1<<64)-1
    def rot(x,n): return ((x<<n)|(x>>(64-n))) & mask
    p1,p2,p3,p4=11400714785074694791,14029467366897019727,1609587929392839161,9650029242287828579
    h=2870177450012600261+width
    if width==8:
        h ^= (rot(((x&mask)*p2)&mask,31)*p1)&mask
        h=(rot(h,27)*p1+p4)&mask
    else:
        h ^= ((x&0xffffffff)*p1)&mask
        h=(rot(h,23)*p2+p3)&mask
    h ^= h>>33; h=(h*p2)&mask; h ^= h>>29; h=(h*p3)&mask
    return h ^ (h>>32)

class Page(bytes):
    def __new__(cls, data, uncompressed):
        obj = super().__new__(cls, data)
        obj.uncompressed = uncompressed
        return obj

def page(kind, header, body, codec=1, prefix=b'', compressed=True, crc=False):
    import zlib  # stdlib, fixture checksums only
    payload = prefix + ((lz4_hadoop_multi if codec == 5 and MULTI5 else lz4 if codec == 5 and RAW5 else COMPRESS[codec])(body) if codec and compressed else body)
    f = [(1,I32,kind),(2,I32,len(prefix)+len(body)),(3,I32,len(payload))]
    if crc:
        chk = zlib.crc32(payload)
        f.append((4,I32,chk if chk < 2**31 else chk-2**32))
    f.append(({0:5,2:7,3:8}[kind],STRUCT,header))
    header_bytes = fields(f)
    return Page(header_bytes+payload,len(header_bytes)+len(prefix)+len(body))

def write(path, specs, groups, codec=1, v2=False, dictionary=True, crc=False, legacy=False, statistics=True, compress_v2=True, indexes=False, bloom=False, bad_index=False, bad_bloom=False, mismatched=False, corrupt_column=None, corrupt_group=None, rle_ids=False, rle_bools=False, all_dict=False, one_page=False, hybrid=None):
    data = bytearray(b'PAR1')
    schema = [[(3,I32,0),(4,BINARY,'schema'),(5,I32,len(specs))]]
    for name,pt,optional,converted in specs:
        s = [(1,I32,pt),(3,I32,int(optional)),(4,BINARY,name)]
        if isinstance(converted,tuple) and converted[0] == 'fixed':
            # ('fixed', length): FIXED_LEN_BYTE_ARRAY with no annotation.
            s.append((2,I32,converted[1]))
        elif isinstance(converted,tuple):
            # ('decimal', scale, precision, logical[, length]): DECIMAL on an
            # integer column, as the converted type, and also as the logical type
            # when asked; with a length, on a FIXED_LEN_BYTE_ARRAY of that many bytes.
            _, dscale, dprec, logical, *length = converted
            if length: s.append((2,I32,length[0]))
            s += [(6,I32,5),(7,I32,dscale),(8,I32,dprec)]
            if logical: s.append((10,STRUCT,[(5,STRUCT,[(1,I32,dscale),(2,I32,dprec)])]))
        elif converted is not None: s.append((6,I32,converted))
        schema.append(s)
    rowgroups=[]
    for gi, group in enumerate(groups):
        cols=[]; rgsize=0
        for ci, ((name,pt,optional,converted), values) in enumerate(zip(specs,group)):
            pages=[]; start=len(data); dict_off=None
            if not values:
                # A zero-row group as common writers emit it: an empty
                # dictionary page, no data page, data_page_offset 0.
                pages.append(page(2,[(1,I32,0),(2,I32,0)],b'',codec,crc=crc))
                chunk=pages[0]; data+=chunk
                md=[(1,I32,pt),(2,LIST,(I32,[0,3])),(3,LIST,(BINARY,[name])),(4,I32,codec),(5,I64,0),(6,I64,pages[0].uncompressed),(7,I64,len(chunk)),(9,I64,0),(11,I64,start)]
                cols.append([(2,I64,start),(3,STRUCT,md)]); rgsize+=pages[0].uncompressed
                continue
            # Three pages force dictionary->plain fallback and independent
            # page boundaries between columns; last page is always PLAIN.
            cuts=[0,max(1,len(values)//3),max(2,2*len(values)//3),len(values)]
            if one_page: cuts=[0,len(values)]
            if mismatched and ci: cuts=[0,2,7,len(values)]
            cuts=sorted(set(min(x,len(values)) for x in cuts))
            vocab=list(dict.fromkeys(x for x in values if x is not None))
            use_dict=dictionary and pt!=0 and bool(vocab)
            if use_dict:
                dict_off=start
                pages.append(page(2,[(1,I32,len(vocab)),(2,I32,2 if legacy else 0)],plain(pt,vocab),codec,crc=crc))
            data_off=start+sum(map(len,pages))
            for k,(lo,hi) in enumerate(zip(cuts,cuts[1:])):
                vals=values[lo:hi]; valid=[x for x in vals if x is not None]
                enc=(2 if legacy else 8) if use_dict and (all_dict or k<len(cuts)-2) else 0
                width=max(0,(len(vocab)-1).bit_length())
                if enc and rle_ids:
                    from itertools import groupby
                    ids=[vocab.index(x) for x in valid]
                    body=bytes([width])+b''.join(var(len(list(run))*2)+v.to_bytes((width+7)//8,'little') for v,run in groupby(ids))
                elif pt==0 and rle_bools:
                    # RLE value encoding: 4-byte length, then a width-1
                    # hybrid stream (runs, then a bit-packed tail).
                    from itertools import groupby
                    bits=[int(x) for x in valid]
                    half=len(bits)//2
                    stream=hybrid(bits,1) if hybrid else b''.join(var(len(list(run))*2)+bytes([v]) for v,run in groupby(bits[:half]))+packed(bits[half:],1)
                    body=struct.pack('<I',len(stream))+stream; enc=3
                else:
                    body=bytes([width])+(hybrid or packed)([vocab.index(x) for x in valid],width) if enc else plain(pt,valid)
                levels=(hybrid if hybrid and not enc else packed)([int(x is not None) for x in vals],1) if optional else b''
                if v2:
                    h=[(1,I32,len(vals)),(2,I32,len(vals)-len(valid)),(3,I32,len(vals)),(4,I32,enc),(5,I32,len(levels)),(6,I32,0),(7,TRUE if compress_v2 else FALSE,compress_v2)]
                    pages.append(page(3,h,body,codec,prefix=levels,crc=crc,compressed=compress_v2))
                else:
                    body=(struct.pack('<I',len(levels))+levels if optional else b'')+body
                    h=[(1,I32,len(vals)),(2,I32,enc),(3,I32,3),(4,I32,3)]
                    pages.append(page(0,h,body,codec,crc=crc))
            chunk=b''.join(pages); data+=chunk
            if name == corrupt_column and corrupt_group in (None, gi): data[start+len(pages[0])-1] ^= 0x80
            raw_size=sum(p.uncompressed for p in pages); rgsize+=raw_size
            md=[(1,I32,pt),(2,LIST,(I32,[0,3,2 if legacy else 8] if use_dict else [3] if pt==0 and rle_bools else [0,3])),(3,LIST,(BINARY,[name])),(4,I32,codec),(5,I64,len(values)),(6,I64,raw_size),(7,I64,len(chunk)),(9,I64,data_off)]
            if dict_off is not None: md.append((11,I64,dict_off))
            valid=[x for x in values if x is not None]
            stats=[(3,I64,len(values)-len(valid))]
            if valid and pt in (1,2):
                stats += [(5,BINARY,plain(pt,[max(valid)])),(6,BINARY,plain(pt,[min(valid)])),(7,TRUE,True),(8,TRUE,True)]
            if statistics: md.append((12,STRUCT,stats))
            cc=[(2,I64,start),(3,STRUCT,md)]
            if indexes and pt in (1,2):
                locs=[]; nulls=[]; lows=[]; highs=[]; offset=data_off
                for pg,(lo,hi) in zip(pages[int(use_dict):],zip(cuts,cuts[1:])):
                    v=[x for x in values[lo:hi] if x is not None]
                    locs.append([(1,I64,offset),(2,I32,len(pg)),(3,I64,lo)])
                    nulls.append(not v); lows.append(plain(pt,[min(v)]) if v else b''); highs.append(plain(pt,[max(v)]) if v else b'')
                    offset+=len(pg)
                if bad_index: locs[1][2]=(3,I64,0)  # invalid row ordering => fallback
                oi=fields([(1,LIST,(STRUCT,locs))])
                ix=fields([(1,LIST,(TRUE,nulls)),(2,LIST,(BINARY,lows)),(3,LIST,(BINARY,highs)),(4,I32,0)])
                cc += [(4,I64,len(data)),(5,I32,len(oi)),(6,I64,len(data)+len(oi)),(7,I32,len(ix))]
                data += oi+ix
            if bloom and pt in (1,2):
                words=[0]*64  # Eight blocks exercise the high-hash block choice.
                salt=[0x47b6137b,0x44974d91,0x8824ad5b,0xa2b7289d,0x705495c7,0x2df1424b,0x9efc4947,0x5c6bfb31]
                for v in valid:
                    h=integer_hash(v,4 if pt==1 else 8); block=((h>>32)*8)>>32
                    for j,k in enumerate(salt): words[block*8+j] |= 1 << (((h*k)&0xffffffff)>>27)
                union=[(2 if bad_bloom else 1,STRUCT,[])]
                bf=fields([(1,I32,256),(2,STRUCT,union),(3,STRUCT,union),(4,STRUCT,union)])+struct.pack('<64I',*words)
                md += [(14,I64,len(data)),(15,I32,len(bf))]; data+=bf
            cols.append(cc)
        rowgroups.append([(1,LIST,(STRUCT,cols)),(2,I64,rgsize),(3,I64,len(group[0]))])
    footer=fields([(1,I32,1),(2,LIST,(STRUCT,schema)),(3,I64,sum(len(g[0]) for g in groups)),(4,LIST,(STRUCT,rowgroups)),(6,BINARY,'rayforce fixture writer')])
    path.write_bytes(data+footer+struct.pack('<I',len(footer))+b'PAR1')

def long_strings(path, rows=8000, size=9000):
    """Decodes to ~72 MB of strings: past one 64 MiB batch pool, so the
    reader must split the row group into smaller batches.  Too large to
    commit; the suite generates it on demand."""
    write(Path(path),[('id',2,False,None),('doc',6,False,0)],
          [[list(range(rows)),[str(i).encode()+b' '+b'x'*(size-len(str(i))-1) for i in range(rows)]]],
          codec=0,dictionary=False)

def dict_strings(path, rows=10000, distinct=20, size=10000):
    """A few long strings repeated through the dictionary on every page: the
    chunk is small, but every row copies an entry into the batch pool."""
    vocab=['%02d '%k+'y'*(size-3) for k in range(distinct)]
    write(Path(path),[('s',6,False,0)],[[[vocab[i%distinct] for i in range(rows)]]],
          codec=0,all_dict=True)

def nul_byte(root):
    """A text value, and a column name, holding a NUL byte, which no symbol
    holds: plain and dictionary encoded.  Generated on demand."""
    root=Path(root)
    for dictionary in (False,True):
        write(root/f'nul-{int(dictionary)}.parquet',[('id',2,False,None),('s',6,False,0)],
              [[[1,2,3,4,5,6],[b'a',b'x\x00y',b'b',b'a',b'x\x00y',b'b']]],dictionary=dictionary)
    write(root/'nul-name.parquet',[('id',2,False,None),('a\x00b',6,False,0)],[[[1],[b'v']]])

if __name__ == '__main__':
    import sys
    if sys.argv[1:2] == ['--nul-byte']:
        nul_byte(sys.argv[2]); sys.exit(0)
    if sys.argv[1:2] == ['--long-strings']:
        long_strings(sys.argv[2]); sys.exit(0)
    if sys.argv[1:2] == ['--dict-strings']:
        dict_strings(sys.argv[2]); sys.exit(0)
    root=Path(__file__).parent
    specs=[('x',1,True,None),('name',6,True,0),('flag',0,True,None),('wide',2,False,None),('day',1,False,6),('ts',2,False,10),('f',5,True,None)]
    rows=[[1,None,3,4,5,None,7,8,9],['alpha','a long string over twelve bytes',None,'','alpha','beta','gamma','delta','z'],[True,None,False,True,False,True,None,False,True],list(range(100,109)),list(range(10957,10966)),[946684800000000+i for i in range(9)],[1.25,None,-2.,3.,4.,5.,6.,7.,8.]]
    for codec in (0,1,5,7):
        for v2 in (False,True):
            write(root/f'flat-{codec}-v{2 if v2 else 1}.parquet',specs,[rows,rows],codec,v2,crc=True)
    RAW5 = True   # codec 5 holding a raw block
    for v2 in (False,True):
        write(root/f'flat-5raw-v{2 if v2 else 1}.parquet',specs,[rows,rows],5,v2,crc=True)
    RAW5 = False
    MULTI5 = True   # codec 5 holding two-chunk frames: refused, naming the frame
    write(root/'multichunk-dict.parquet',specs,[rows],5)
    write(root/'multichunk-plain.parquet',specs,[rows],5,dictionary=False)
    MULTI5 = False
    write(root/'legacy.parquet',specs,[rows,rows],legacy=True)
    write(root/'v2-uncompressed.parquet',specs,[rows,rows],v2=True,compress_v2=False)
    write(root/'no-statistics.parquet',specs,[rows,rows],statistics=False)
    write(root/'empty.parquet',specs,[])
    write(root/'all-null.parquet',[('x',1,True,None),('s',6,True,0)],[[[None]*9,[None]*9]],v2=True)
    write(root/'bool.parquet',[('b',0,False,None)],[[[True,False]*5]],v2=True)
    bools=[True,True,True,None,False,True,False,False,True,None,True,False,True,True,False,False,True,False,True,True]
    for v2 in (False,True):
        write(root/f'bool-rle-v{2 if v2 else 1}.parquet',[('b',0,True,None)],[[bools],[bools[::-1]]],v2=v2,rle_bools=True)
    # TIMESTAMP_MILLIS (converted 9) outside the nanosecond range:
    # 9999-12-31 and 1000-01-01.
    write(root/'timestamp-range.parquet',[('ts',2,False,9)],
          [[[946684800000,253402214400000,946684801000,-30610224000000]]],dictionary=False)
    write(root/'empty-group.parquet',[('x',2,True,None),('s',6,False,0)],
          [[[1,None,3],['one','two','three']],[[],[]],[[4,5],['four','five']]])
    write(root/'sentinels.parquet',[('i',1,False,None),('l',2,False,None),('f',5,False,None),('s',6,False,0)],[[[-2**31,2],[-2**63,3],[float('nan'),1.],['','x']]],dictionary=False)

    for v2 in (False,True):
        for bad in (False,True):
            write(root/f'indexed-v{2 if v2 else 1}{"-bad" if bad else ""}.parquet',specs,[rows,rows],v2=v2,indexes=True,bad_index=bad,mismatched=True)
    for bad in (False,True):
        write(root/f'bloom{"-bad" if bad else ""}.parquet',specs,[rows,rows],bloom=True,bad_bloom=bad)
    write(root/'indexed-null.parquet',[('x',1,True,None),('row',2,False,None)],[[[None]*3+[4,5,6]+[None]*3,list(range(9))]],indexes=True,mismatched=True)
    # Large required PLAIN values exercise SIMD, multiple batches and worker migration.
    n=70003
    write(root/'parallel.parquet',[('x',1,False,None),('y',2,False,None),('s',6,False,0)],
          [[list(range(n)),[i*10000000001 for i in range(n)],['s'+str(i%11) for i in range(n)]]],dictionary=False)

    write(root/'projection.parquet',specs,[rows],crc=True,corrupt_column='name')
    # Hybrid RLE/bit-packed streams whose end is the question (#1658), as
    # one page of one column: the dictionary ids of a required column, or
    # the definition levels of an optional PLAIN one.  Each `shape` writes
    # the page's values as the stream, then shapes its end.
    def hybrid_end(shape):
        def stream(values, width):
            n=len(values)
            if shape == 'padded':     # the final run declares 3 groups: 24 values for n <= 7
                return var(3*2+1) + sum(v << (i*width) for i,v in enumerate(values)).to_bytes(3*width,'little')
            if shape == 'truncated':  # 3 groups declared, the bytes of one
                return var(3*2+1) + sum(v << (i*width) for i,v in enumerate(values)).to_bytes(width,'little')
            if shape == 'long-rle':   # the last value as an RLE run of 9
                return packed(values[:-1],width) + var(9*2) + values[-1].to_bytes((width+7)//8,'little')
            if shape == 'zero-run':   # a run of no values first
                return var(0) + packed(values,width)
            if shape == 'run-after':  # a run once the values are complete
                return packed(values,width) + rle([values[0]],width)
            raise ValueError(shape)
        return stream
    (root/'hybrid').mkdir(exist_ok=True)
    ids=['alpha','beta','gamma','beta','alpha']
    levels=['one',None,'three',None,'five','six']
    for shape in ('padded','truncated','long-rle','zero-run','run-after'):
        write(root/'hybrid'/f'ids-{shape}.parquet',[('s',6,False,0)],[[ids]],codec=0,all_dict=True,one_page=True,hybrid=hybrid_end(shape))
        write(root/'hybrid'/f'bools-{shape}.parquet',[('b',0,False,None)],[[[True,False,True,True,False]]],codec=0,v2=True,
              one_page=True,rle_bools=True,hybrid=hybrid_end(shape))
        for v2 in (False,True):
            write(root/'hybrid'/f'defs-{shape}-v{2 if v2 else 1}.parquet',[('s',6,True,0)],[[levels]],codec=0,v2=v2,
                  dictionary=False,one_page=True,hybrid=hybrid_end(shape))
    # Columns named like builtins, and a payload that is corrupt only in the
    # second row group (x 101..109): a query the reader plans reads only the
    # columns it names and prunes that group by x's statistics, any other
    # decodes the corrupt pages and fails (#1921).
    write(root/'heads.parquet',[('x',2,False,None),('sum',2,False,None),('max',2,False,None),('and',2,False,None),('like',6,False,0),('tag',6,False,0),('pad',6,False,0)],
          [[list(range(1,10)),list(range(10,19)),list(range(20,29)),[0]*9,['l']*9,['ab','b','ac','c','ad','d','ae','e','af'],['p']*9],
           [list(range(101,110)),list(range(10,19)),list(range(20,29)),[0]*9,['l']*9,['ab','b','ac','c','ad','d','ae','e','af'],['p']*9]],
          crc=True,corrupt_column='pad',corrupt_group=1)
    write(root/'simd-sentinels.parquet',[('x',1,False,None),('y',2,False,None)],
          [[[(-2**31 if i%7==0 else i) for i in range(39)],[(-2**63 if i%5==0 else i) for i in range(39)]]],dictionary=False)
    # Distinct row groups, pooled strings and nulls expose ordering/merge bugs.
    starts=[0,5003,15004,22005,27006,33007,39008]
    groups=[]
    for g,lo in enumerate(starts):
        hi=starts[g+1] if g+1<len(starts) else 44009
        groups.append([list(range(lo,hi)),[None if i%13==0 else i*3 for i in range(lo,hi)],
                       ['long pooled string row '+str(i) for i in range(lo,hi)]])
    write(root/'row-groups.parquet',[('x',1,False,None),('y',2,True,None),('s',6,False,0)],groups,dictionary=False,indexes=True)
    # Numeric-only (direct path), 7 uneven row groups over 200000 rows, so
    # row-group boundaries fall inside 65536-row zone chunks. x is clustered,
    # y is unclustered with nulls every 13th row.
    starts=[0,30001,70002,100003,131075,170006,190007]
    groups=[]
    for g,lo in enumerate(starts):
        hi=starts[g+1] if g+1<len(starts) else 200000
        groups.append([list(range(lo,hi)),[None if i%13==0 else (i*7919)%1000003 for i in range(lo,hi)]])
    write(root/'zones.parquet',[('x',1,False,None),('y',2,True,None)],groups,dictionary=False)
    write(root/'unix.parquet',[('day',1,False,None),('ts',2,False,None),('s',6,False,0)],
          [[[10957,10958],[946684800,946684801],['pooled string number one','pooled string number two']]],dictionary=False)
    write(root/'rle-runs.parquet',[('x',1,False,None),('y',2,False,None),('s',6,False,0)],
          [[[7]*4099+[9]*4100,[11]*4099+[13]*4100,['a repeated pooled string']*4099+['']*4100]]*3,rle_ids=True)
    for dictionary in (False,True):
        write(root/f'strict-collisions-{int(dictionary)}.parquet',
              [('i',1,False,None),('j',2,False,None),('f',5,False,None),('s',6,True,0)],
              [[[1,-2147483648,2],[1,-9223372036854775808,2],[1.,float('nan'),2.],['ok','',None]]],dictionary=dictionary)
    write(root/'strict-good.parquet',[('i',1,True,None),('s',6,True,0)],
          [[[1,None,2],['hello','\u00a2\u20ac\U0001f30d',None]]])
    for i,bad in enumerate([b'\x80',b'\xc0\x80',b'\xe0\x80\x80',b'\xed\xa0\x80',b'\xf4\x90\x80\x80',b'\xf5\x80\x80\x80',b'\xe2\x82',b'\xe2x\x80']):
        write(root/f'strict-utf8-{i}.parquet',[('s',6,False,0)],[[[bad]]],dictionary=i%2==0)
    # UINT_64 (converted type 14) is read as I64 and refuses a value above
    # INT64_MAX. Values are the two's-complement bit patterns of the unsigned
    # ones: -1 is 2**64-1, -2**63 is 2**63 (the I64 null sentinel's pattern).
    # One column per decode path: required PLAIN (bulk copy), optional with
    # every value present (bulk copy), optional with nulls (value by value),
    # and, with a dictionary, the value-by-value path.
    good=list(range(9))+[2**63-1]
    for dictionary in (False,True):
        write(root/f'uint64-{int(dictionary)}.parquet',[('req',2,False,14),('opt',2,True,14),('nul',2,True,14)],
              [[good,good,[None if i%3==0 else x for i,x in enumerate(good)]]],dictionary=dictionary)
        for kind,bad in (('max',-1),('edge',-2**63)):
            vals=good[:-1]+[bad]
            for shape,col in (('req',('c',2,False,14)),('opt',('c',2,True,14)),('nul',('c',2,True,14))):
                v=[None if shape=='nul' and i%3==0 and i<9 else x for i,x in enumerate(vals)]
                write(root/f'uint64-{kind}-{shape}-{int(dictionary)}.parquet',[col],[[v]],dictionary=dictionary)
    # An OPTIONAL page of at least 16384 rows with every value present takes
    # the bulk copy: three such pages per column. 'ok' holds in range values,
    # 'bad' ends with 2**64-1.
    n=3*16384
    write(root/'uint64-bulk.parquet',[('ok',2,True,14),('bad',2,True,14)],
          [[list(range(n)),list(range(n-1))+[-1]]],codec=0,dictionary=False)
    # DECIMAL on INT32/INT64 reads as F64 (stored / 10**scale): required, optional
    # with nulls, converted type only and with the logical type, plain and
    # dictionary encoded. Prices at scale 9, a quantity at scale 3, a negative
    # value and zero.
    px=[7189430000000,7182430000000,1,-5,0,123456789,2**53,-2**53,99999999999999999,5]
    qty=[246092,70909,0,-7,1,999999999,-999999999,3,4,5]
    opt=[None if i%3==0 else x for i,x in enumerate(px)]
    for logical in (False,True):
        for dictionary in (False,True):
            specs_dec=[('px',2,False,('decimal',9,18,logical)),('qty',1,False,('decimal',3,9,logical)),('opt',2,True,('decimal',2,18,logical))]
            write(root/f'decimal-{int(logical)}-{int(dictionary)}.parquet',specs_dec,[[px,qty,opt]],dictionary=dictionary)
    # Refused: a decimal on a byte array (fixed or variable length), whose
    # values are no integers, and a scale above the precision.
    write(root/'decimal-binary.parquet',[('d',6,False,('decimal',2,10,True))],[[[b'\x01',b'\x02']]],dictionary=False)
    # DECIMAL on a FIXED_LEN_BYTE_ARRAY: the unscaled integer, big-endian two's
    # complement, in `length` bytes. A DECIMAL(38,19) in 16 bytes, a DECIMAL(20,4)
    # in 9 (nullable, to check the sign extension of a short length), a DECIMAL(9,2)
    # in 4, beside an integer column. Dictionary and plain pages, v1 and v2 pages.
    def be(n, length): return n.to_bytes(length, 'big', signed=True)
    wide_vals=[0, 5*10**18, -2*10**19, 1234500000000000000000, -10**37, 10**38-1, 1, 71894300000000000000000]
    mid_vals=[12345678, None, -1, 10**18, 0, None, -12345678, 7]
    narrow_vals=[12345, -1, 0, 99999999, -99999999, 1, 100, -100]
    ids=list(range(1,9))
    def be_min(n): return be(n, max(1, (n.bit_length()+8)//8))   # shortest two's complement
    var_vals=[1, -1, 255, -256, 10**20, -10**20, 0, 12345678901234567890123]
    specs_wide=[('id',1,False,None),
                ('wide',7,False,('decimal',19,38,True,16)),
                ('mid',7,True,('decimal',4,20,True,9)),
                ('narrow',7,False,('decimal',2,9,False,4)),
                ('var',6,False,('decimal',3,30,True))]
    rows_wide=[ids,[be(x,16) for x in wide_vals],[None if x is None else be(x,9) for x in mid_vals],[be(x,4) for x in narrow_vals],[be_min(x) for x in var_vals]]
    for dictionary in (False,True):
        for v2 in (False,True):
            write(root/f'decimal-wide-{int(dictionary)}-{int(v2)}.parquet',specs_wide,[rows_wide],codec=0,v2=v2,dictionary=dictionary)
    # Rounding of the unscaled integer to a double: exact below 2^53, ties to even
    # above (2^53+1 down, 2^53+3 up, 2^100 plus half an ulp down, plus one up).
    round_vals=[2**53+1, 2**53+3, -(2**53+1), 2**100+2**47, 2**100+2**47+1, -(2**100+2**47+1), 10**38-1, -(10**38-1)]
    write(root/'decimal-round.parquet',[('d',7,False,('decimal',0,38,True,16))],[[[be(x,16) for x in round_vals]]],codec=0,dictionary=False)
    # Columns the reader does not read, beside two it does: a DECIMAL on a
    # BYTE_ARRAY, a FIXED_LEN_BYTE_ARRAY with no annotation and an INT96.
    specs_unsupported=[('id',1,False,None),('amount',2,False,('decimal',3,18,True)),
                       ('blob_dec',6,False,('decimal',2,10,True)),
                       ('fixed',7,False,('fixed',16)),('i96',3,False,None)]
    rows_unsupported=[[1,2,3],[1500,-250,0],[b'\x01',b'\x02',b'\x03'],[bytes([i])*16 for i in (1,2,3)],[bytes([i])*12 for i in (1,2,3)]]
    write(root/'unsupported-columns.parquet',specs_unsupported,[rows_unsupported],codec=0,dictionary=False)
    write(root/'decimal-bad-scale.parquet',[('d',2,False,('decimal',5,3,True))],[[[1,2,3]]],dictionary=False)
    # Raw infinities, which the reader turns into the float null (#1769):
    # DOUBLE and FLOAT, plain and dictionary-encoded, required and optional.
    inf, ninf = float('inf'), float('-inf')
    inf_rows=[[inf,1.5,ninf,2.5,inf,3.5,ninf,4.5,5.5],[inf,1.5,ninf,2.5,inf,3.5,ninf,4.5,5.5],
              [inf,None,ninf,2.5,None,3.5,inf,4.5,5.5],[inf,None,ninf,2.5,None,3.5,inf,4.5,5.5]]
    inf_specs=[('d',5,False,None),('f',4,False,None),('od',5,True,None),('of',4,True,None)]
    for dictionary in (False,True):
        write(root/f'infinities-{int(dictionary)}.parquet',inf_specs,[inf_rows],codec=0,dictionary=dictionary)
    # Column names longer than a string cell holds inline (12 bytes), so a
    # text vector of them takes its pool: the parted import's schema of
    # names (#1916), with a text column to import as SYM.
    write(root/'long-names.parquet',[('a_long_integer_column',1,False,None),('a_long_text_column',6,False,0)],
          [[[1,2,3,4],['alpha','beta','alpha','gamma']]],codec=0)
