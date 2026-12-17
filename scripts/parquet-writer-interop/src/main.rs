//! arrow-rs side of scripts/parquet-writer-interop.py.
//!
//! Reads one Parquet file with the arrow-rs `parquet` crate and prints one
//! JSON document: the Arrow schema it infers, the Parquet schema, the footer
//! metadata, every page header, and every value.  Values are written so that
//! nothing is lost on the way to the comparison: a null is JSON `null`,
//! integers are decimal strings, doubles are the hex of their IEEE-754 bits,
//! and byte arrays (STRING or not) are the hex of their bytes.

use std::fs::File;

use arrow_array::{Array, BinaryArray, Float64Array, Int64Array, StringArray};
use arrow_schema::DataType;
use parquet::arrow::arrow_reader::ParquetRecordBatchReaderBuilder;
use parquet::column::page::Page;
use parquet::file::reader::{FileReader, SerializedFileReader};
use serde_json::{json, Value};

fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{:02x}", x)).collect()
}

fn main() {
    let path = std::env::args().nth(1).expect("usage: parquet-writer-interop FILE");
    if let Err(e) = run(&path) {
        eprintln!("arrow-rs: {}", e);
        std::process::exit(1);
    }
}

fn run(path: &str) -> Result<(), Box<dyn std::error::Error>> {
    let builder = ParquetRecordBatchReaderBuilder::try_new(File::open(path)?)?;
    let meta = builder.metadata().clone();
    let schema = builder.schema().clone();

    let arrow_fields: Vec<Value> = schema
        .fields()
        .iter()
        .map(|f| json!({"name": f.name(), "type": format!("{}", f.data_type()), "nullable": f.is_nullable()}))
        .collect();

    let fm = meta.file_metadata();
    let descr = fm.schema_descr();
    let parquet_columns: Vec<Value> = descr
        .columns()
        .iter()
        .map(|c| {
            let info = c.self_type().get_basic_info();
            json!({
                "name": c.name(),
                "physical": format!("{}", c.physical_type()),
                "logical": c.logical_type_ref().map(|l| format!("{:?}", l)),
                "converted": format!("{}", c.converted_type()),
                "repetition": format!("{}", info.repetition()),
                "max_def_level": c.max_def_level(),
                "max_rep_level": c.max_rep_level(),
            })
        })
        .collect();

    let reader = SerializedFileReader::new(File::open(path)?)?;
    let mut groups = Vec::new();
    for (g, rg) in meta.row_groups().iter().enumerate() {
        let mut chunks = Vec::new();
        let rgr = reader.get_row_group(g)?;
        for (c, cc) in rg.columns().iter().enumerate() {
            let mut pages = Vec::new();
            for page in rgr.get_column_page_reader(c)? {
                let page = page?;
                pages.push(match &page {
                    Page::DataPage { num_values, encoding, def_level_encoding, rep_level_encoding, statistics, .. } => json!({
                        "type": "DATA_PAGE", "num_values": num_values,
                        "encoding": format!("{}", encoding),
                        "def_level_encoding": format!("{}", def_level_encoding),
                        "rep_level_encoding": format!("{}", rep_level_encoding),
                        "statistics": statistics.is_some(),
                    }),
                    Page::DataPageV2 { num_values, .. } => json!({"type": "DATA_PAGE_V2", "num_values": num_values}),
                    Page::DictionaryPage { .. } => json!({"type": "DICTIONARY_PAGE"}),
                });
            }
            chunks.push(json!({
                "path": cc.column_path().string(),
                "physical": format!("{}", cc.column_type()),
                "codec": format!("{}", cc.compression()),
                "encodings": cc.encodings().map(|e| format!("{}", e)).collect::<Vec<_>>(),
                "num_values": cc.num_values(),
                "compressed_size": cc.compressed_size(),
                "uncompressed_size": cc.uncompressed_size(),
                "data_page_offset": cc.data_page_offset(),
                "dictionary_page_offset": cc.dictionary_page_offset(),
                "statistics": cc.statistics().is_some(),
                "column_index_offset": cc.column_index_offset(),
                "offset_index_offset": cc.offset_index_offset(),
                "bloom_filter_offset": cc.bloom_filter_offset(),
                "pages": pages,
            }));
        }
        groups.push(json!({"num_rows": rg.num_rows(), "columns": chunks}));
    }

    let mut values: Vec<Vec<Value>> = vec![Vec::new(); schema.fields().len()];
    for batch in builder.build()? {
        let batch = batch?;
        for (c, col) in batch.columns().iter().enumerate() {
            let out = &mut values[c];
            match col.data_type() {
                DataType::Int64 => {
                    let a = col.as_any().downcast_ref::<Int64Array>().unwrap();
                    for i in 0..a.len() {
                        out.push(if a.is_null(i) { Value::Null } else { json!(a.value(i).to_string()) });
                    }
                }
                DataType::Float64 => {
                    let a = col.as_any().downcast_ref::<Float64Array>().unwrap();
                    for i in 0..a.len() {
                        out.push(if a.is_null(i) { Value::Null } else { json!(format!("{:016x}", a.value(i).to_bits())) });
                    }
                }
                DataType::Utf8 => {
                    let a = col.as_any().downcast_ref::<StringArray>().unwrap();
                    for i in 0..a.len() {
                        out.push(if a.is_null(i) { Value::Null } else { json!(hex(a.value(i).as_bytes())) });
                    }
                }
                DataType::Binary => {
                    let a = col.as_any().downcast_ref::<BinaryArray>().unwrap();
                    for i in 0..a.len() {
                        out.push(if a.is_null(i) { Value::Null } else { json!(hex(a.value(i))) });
                    }
                }
                other => return Err(format!("unexpected column type {}", other).into()),
            }
        }
    }

    let doc = json!({
        "arrow_fields": arrow_fields,
        "parquet_columns": parquet_columns,
        "num_rows": fm.num_rows(),
        "version": fm.version(),
        "created_by": fm.created_by(),
        "key_value_metadata": fm.key_value_metadata().map(|v| v.len()),
        "row_groups": groups,
        "values": values,
    });
    println!("{}", doc);
    Ok(())
}
