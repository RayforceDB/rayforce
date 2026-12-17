# arrow-rs reader for the `.parquet.write` interop check

`scripts/parquet-writer-interop.py` writes a set of cases with
`.parquet.write` and reads every file back with Rayforce, DuckDB and arrow-rs,
checking each reader on its own (names, types, nullability, null rows, exact
values, and the footer and page metadata). This crate is its arrow-rs side: it
prints one Parquet file's Arrow schema, Parquet schema, metadata, page headers
and values as JSON (nulls as `null`, doubles as IEEE-754 bit patterns, bytes
as hex).

It is opt-in development tooling, outside the default build and CI.

```sh
make                                       # ./rayforce
cargo build --release --manifest-path scripts/parquet-writer-interop/Cargo.toml
python3 scripts/parquet-writer-interop.py \
    --duckdb duckdb \
    --arrow-rs scripts/parquet-writer-interop/target/release/parquet-writer-interop
```

A reader that is not installed is reported `UNAVAILABLE`, never as a pass;
`--require-all` turns that into exit status 2.

Checked with DuckDB CLI v1.4.3 and v2.0.1 and the `parquet` crate 60.2.0
(arrow-rs). DuckDB's `-json` output differs between those versions (an empty
`MAP` is `"{}"` in 1.4.x and `{}` in 2.0.x; a `UBIGINT` is a number in 1.4.x
and a string in 2.0.x), so the script counts map entries in SQL rather than
testing the rendered value.
