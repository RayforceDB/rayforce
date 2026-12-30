# Page reader for the `.parquet.write` interop check

`scripts/parquet-writer-interop.py` writes a set of cases with
`.parquet.write` and reads every file back with Rayforce, an oracle and a
page reader, checking each reader on its own (names, types, nullability, null
rows, exact values, and the footer and page metadata). This crate is the page
reader: built on the `parquet` crate, it prints one Parquet file's Arrow
schema, Parquet schema, metadata, page headers and values as JSON (nulls as
`null`, doubles as IEEE-754 bit patterns, bytes as hex).

It is opt-in development tooling, outside the default build and CI.

```sh
make                                       # ./rayforce
cargo build --release --manifest-path scripts/parquet-writer-interop/Cargo.toml
python3 scripts/parquet-writer-interop.py \
    --oracle /path/to/sql-cli \
    --page-reader scripts/parquet-writer-interop/target/release/parquet-writer-interop
```

The two flags expect:

- `--oracle`: a reference SQL command-line program, the same kind
  `scripts/parquet-verify.py` takes. The script runs it as
  `EXE -json -c SQL` and expects a JSON array of row objects on standard
  output. The SQL uses the table functions `read_parquet` (with
  `file_row_number = true`), `parquet_schema`, `parquet_metadata`,
  `parquet_file_metadata` and `parquet_kv_metadata`, so the program must
  provide them. A name is looked up on `PATH`; there is no default.
- `--page-reader`: the binary this crate builds. When the flag is left out,
  the script uses `scripts/parquet-writer-interop/target/release/parquet-writer-interop`
  if it exists.

A reader that is not given or not installed is reported `UNAVAILABLE`, never
as a pass; `--require-all` turns that into exit status 2.

Checked with two releases of the oracle and the `parquet` crate 60.2.0. The
oracle's `-json` output differed between those releases (an empty `MAP` was
`"{}"` in one and `{}` in the other; a `UBIGINT` was a number in one and a
string in the other), so the script counts map entries in SQL rather than
testing the rendered value.
