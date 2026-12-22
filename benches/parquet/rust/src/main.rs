#![forbid(unsafe_code)]

use arrow_arith::aggregate::{max as arr_max, min as arr_min};
use arrow_arith::boolean::and as arr_and;
use arrow_array::cast::AsArray;
use arrow_array::types::{Float64Type, Int32Type, Int64Type};
use arrow_array::{Array, BinaryArray, BooleanArray, Int32Array, Int64Array, StringArray};
use arrow_ord::cmp::{eq, gt, gt_eq, lt, lt_eq, neq};
use arrow_schema::{ArrowError, DataType};
use arrow_select::filter::filter as arr_filter;
use bytes::Bytes;
use parquet::arrow::arrow_reader::{ArrowPredicateFn, ParquetRecordBatchReaderBuilder, RowFilter};
use parquet::arrow::ProjectionMask;
use parquet::basic::{ColumnOrder, ConvertedType, LogicalType, Type as PhysicalType};
use parquet::errors::{ParquetError, Result as ParquetResult};
use parquet::file::reader::{ChunkReader, FileReader, Length, SerializedFileReader};
use parquet::file::statistics::Statistics;
use parquet::schema::types::ColumnDescriptor;
use std::fs::File;
use std::io::{BufReader, Read};
use std::os::unix::fs::FileExt;
use std::process;
use std::sync::{Arc, Mutex};

#[derive(Clone, Copy, PartialEq, Eq)]
enum IoMode {
    Pooled,
    File,
    Bytes,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum FilterMode {
    RowFilter,
    ProjFilter,
}

#[derive(Clone, Copy)]
enum Op {
    Eq,
    Ne,
    Lt,
    Le,
    Gt,
    Ge,
}

#[derive(Clone)]
struct Predicate {
    col: String,
    op: Op,
    val: String,
}

#[derive(Clone)]
enum TypedVal {
    Int32(i32),
    Int64(i64),
    Float64(f64),
    Bytes(Vec<u8>),
}

/// Owned byte buffer backed by a recycled `Vec<u8>` returned to `pool` on drop.
/// Keeps its allocated length intact so reuse never re-zeros or triggers repeated
/// glibc `mmap`/`munmap` + minor page faults for chunks above `M_MMAP_THRESHOLD`.
struct PooledBuf {
    buf: Vec<u8>,
    len: usize,
    pool: Arc<Mutex<Vec<Vec<u8>>>>,
}

impl AsRef<[u8]> for PooledBuf {
    fn as_ref(&self) -> &[u8] {
        &self.buf[..self.len]
    }
}

impl Drop for PooledBuf {
    fn drop(&mut self) {
        let buf = std::mem::take(&mut self.buf);
        if buf.capacity() >= 4096 {
            if let Ok(mut guard) = self.pool.lock() {
                if guard.len() < 16 {
                    guard.push(buf);
                }
            }
        }
    }
}

/// Safe `ChunkReader` over `std::fs::File` using positioned `read_exact_at` (`pread`)
/// and a pooled `Vec<u8>` slab (zero `unsafe`, zero per-row-group `mmap`/`munmap` churn).
#[derive(Clone)]
struct PooledFileReader {
    file: Arc<File>,
    len: u64,
    pool: Arc<Mutex<Vec<Vec<u8>>>>,
}

impl PooledFileReader {
    fn open(path: &str) -> Result<Self, String> {
        let file = File::open(path).map_err(|e| e.to_string())?;
        let len = file.metadata().map_err(|e| e.to_string())?.len();
        Ok(Self {
            file: Arc::new(file),
            len,
            pool: Arc::new(Mutex::new(Vec::with_capacity(4))),
        })
    }
}

impl Length for PooledFileReader {
    fn len(&self) -> u64 {
        self.len
    }
}

struct PositionedFileRead {
    file: Arc<File>,
    pos: u64,
    len: u64,
}

impl Read for PositionedFileRead {
    fn read(&mut self, buf: &mut [u8]) -> std::io::Result<usize> {
        if self.pos >= self.len || buf.is_empty() {
            return Ok(0);
        }
        let n = self.file.read_at(buf, self.pos)?;
        self.pos += n as u64;
        Ok(n)
    }
}

impl ChunkReader for PooledFileReader {
    type T = BufReader<PositionedFileRead>;

    fn get_read(&self, start: u64) -> ParquetResult<Self::T> {
        Ok(BufReader::new(PositionedFileRead {
            file: Arc::clone(&self.file),
            pos: start.min(self.len),
            len: self.len,
        }))
    }

    fn get_bytes(&self, start: u64, length: usize) -> ParquetResult<Bytes> {
        let end = start
            .checked_add(length as u64)
            .ok_or_else(|| ParquetError::EOF("chunk offset overflow".into()))?;
        if end > self.len {
            return Err(ParquetError::EOF(format!(
                "requested range {start}..{end} exceeds file length {}",
                self.len
            )));
        }
        let mut buf = {
            let mut guard = self
                .pool
                .lock()
                .map_err(|_| ParquetError::General("buffer pool lock poisoned".into()))?;
            if let Some(pos) = guard.iter().position(|b| b.len() >= length) {
                guard.swap_remove(pos)
            } else {
                guard.pop().unwrap_or_default()
            }
        };
        if buf.len() < length {
            buf.resize(length, 0);
        }
        if length > 0 {
            self.file
                .read_exact_at(&mut buf[..length], start)
                .map_err(|e| ParquetError::General(e.to_string()))?;
        }
        Ok(Bytes::from_owner(PooledBuf {
            buf,
            len: length,
            pool: Arc::clone(&self.pool),
        }))
    }
}

/// 4-way independent exact `i128` accumulator over `&[i64]` (overflow-proof, breaks
/// the serial carry chain while staying single-pass).
#[inline]
fn sum_i64_slice_exact(vals: &[i64]) -> i128 {
    let mut s0: i128 = 0;
    let mut s1: i128 = 0;
    let mut s2: i128 = 0;
    let mut s3: i128 = 0;
    let chunks = vals.chunks_exact(4);
    let rem = chunks.remainder();
    for c in chunks {
        s0 += c[0] as i128;
        s1 += c[1] as i128;
        s2 += c[2] as i128;
        s3 += c[3] as i128;
    }
    let mut total = (s0 + s1) + (s2 + s3);
    for &v in rem {
        total += v as i128;
    }
    total
}

/// Vectorizable chunked `i32 -> i64 -> i128` exact sum (each chunk of <= 65536 `i32`s
/// fits in `i64` with 16 bits of headroom, avoiding overflow).
#[inline]
fn sum_i32_slice_exact(vals: &[i32]) -> i128 {
    let mut total: i128 = 0;
    for chunk in vals.chunks(65536) {
        let mut s: i64 = 0;
        for &v in chunk {
            s += v as i64;
        }
        total += s as i128;
    }
    total
}

#[inline]
fn sum_i64_array_exact(a: &Int64Array) -> (u64, i128) {
    let vals = a.values().as_ref();
    let Some(nulls) = a.nulls() else {
        return (vals.len() as u64, sum_i64_slice_exact(vals));
    };
    let mut count: u64 = 0;
    let mut total: i128 = 0;
    for (start, end) in nulls.valid_slices() {
        count += (end - start) as u64;
        total += sum_i64_slice_exact(&vals[start..end]);
    }
    (count, total)
}

#[inline]
fn sum_i32_array_exact(a: &Int32Array) -> (u64, i128) {
    let vals = a.values().as_ref();
    let Some(nulls) = a.nulls() else {
        return (vals.len() as u64, sum_i32_slice_exact(vals));
    };
    let mut count: u64 = 0;
    let mut total: i128 = 0;
    for (start, end) in nulls.valid_slices() {
        count += (end - start) as u64;
        total += sum_i32_slice_exact(&vals[start..end]);
    }
    (count, total)
}

fn parse_pred(s: &str) -> Result<Predicate, String> {
    let ops = [
        ("!=", Op::Ne),
        ("<=", Op::Le),
        (">=", Op::Ge),
        ("==", Op::Eq),
        ("=", Op::Eq),
        ("<", Op::Lt),
        (">", Op::Gt),
    ];
    for (tok, op) in ops {
        if let Some(idx) = s.find(tok) {
            return Ok(Predicate {
                col: s[..idx].to_string(),
                op,
                val: s[idx + tok.len()..].to_string(),
            });
        }
    }
    Err(format!("invalid predicate: {s}"))
}

#[inline]
fn cmp_f64(a: f64, op: Op, b: f64) -> bool {
    match op {
        Op::Eq => a == b,
        Op::Ne => a != b,
        Op::Lt => a < b,
        Op::Le => a <= b,
        Op::Gt => a > b,
        Op::Ge => a >= b,
    }
}

fn cmp_datum(
    lhs: &dyn arrow_array::Datum,
    op: Op,
    rhs: &dyn arrow_array::Datum,
) -> Result<BooleanArray, ArrowError> {
    match op {
        Op::Eq => eq(lhs, rhs),
        Op::Ne => neq(lhs, rhs),
        Op::Lt => lt(lhs, rhs),
        Op::Le => lt_eq(lhs, rhs),
        Op::Gt => gt(lhs, rhs),
        Op::Ge => gt_eq(lhs, rhs),
    }
}

fn eval_pred_col(col: &dyn Array, op: Op, val: &TypedVal) -> Result<BooleanArray, ArrowError> {
    match val {
        TypedVal::Int32(t) => {
            let a = col.as_primitive::<Int32Type>();
            cmp_datum(&a, op, &Int32Array::new_scalar(*t))
        }
        TypedVal::Int64(t) => {
            let a = col.as_primitive::<Int64Type>();
            cmp_datum(&a, op, &Int64Array::new_scalar(*t))
        }
        TypedVal::Float64(t) => {
            // Use IEEE 754 float comparisons instead of arrow-ord's total_cmp
            // (which treats NaN == NaN and NaN > +inf).
            let a = col.as_primitive::<Float64Type>();
            let target = *t;
            Ok(BooleanArray::from_unary(a, |x| cmp_f64(x, op, target)))
        }
        TypedVal::Bytes(b) => {
            if let Some(a) = col.as_string_opt::<i32>() {
                let s = std::str::from_utf8(b)
                    .map_err(|e| ArrowError::InvalidArgumentError(e.to_string()))?;
                cmp_datum(&a, op, &StringArray::new_scalar(s))
            } else if let Some(a) = col.as_binary_opt::<i32>() {
                cmp_datum(&a, op, &BinaryArray::new_scalar(b.as_slice()))
            } else {
                Err(ArrowError::NotYetImplemented(format!(
                    "unsupported byte-array arrow type: {}",
                    col.data_type()
                )))
            }
        }
    }
}

fn is_unsigned_col(col: &ColumnDescriptor) -> bool {
    if matches!(
        col.logical_type(),
        Some(LogicalType::Integer {
            is_signed: false,
            ..
        })
    ) {
        return true;
    }
    matches!(
        col.converted_type(),
        ConvertedType::UINT_8
            | ConvertedType::UINT_16
            | ConvertedType::UINT_32
            | ConvertedType::UINT_64
    )
}

fn is_non_lex_bytes_col(col: &ColumnDescriptor) -> bool {
    if matches!(
        col.logical_type(),
        Some(LogicalType::Decimal { .. } | LogicalType::Uuid | LogicalType::Float16)
    ) {
        return true;
    }
    matches!(
        col.converted_type(),
        ConvertedType::DECIMAL | ConvertedType::INTERVAL
    )
}

fn stats_can_match(
    stats: &Statistics,
    num_rows: i64,
    col: &ColumnDescriptor,
    col_order: Option<&ColumnOrder>,
    pred: &Predicate,
) -> bool {
    if num_rows <= 0 {
        return false;
    }
    if let Some(nc) = stats.null_count_opt() {
        if nc >= num_rows as u64 {
            return false;
        }
    }
    if matches!(col.physical_type(), PhysicalType::FLOAT | PhysicalType::DOUBLE) {
        if let Ok(v) = pred.val.parse::<f64>() {
            if v.is_nan() {
                return matches!(pred.op, Op::Ne);
            }
        }
    }
    if !matches!(col_order, Some(ColumnOrder::TYPE_DEFINED_ORDER(_))) {
        return true;
    }
    if stats.is_min_max_deprecated() {
        return true;
    }
    match stats {
        Statistics::Int32(s) => {
            if is_unsigned_col(col) {
                return true;
            }
            let (Some(&mn), Some(&mx)) = (s.min_opt(), s.max_opt()) else {
                return true;
            };
            let Ok(v) = pred.val.parse::<i32>() else {
                return true;
            };
            match pred.op {
                Op::Eq => v >= mn && v <= mx,
                Op::Ne => !(mn == mx && mn == v),
                Op::Lt => mn < v,
                Op::Le => mn <= v,
                Op::Gt => mx > v,
                Op::Ge => mx >= v,
            }
        }
        Statistics::Int64(s) => {
            if is_unsigned_col(col) {
                return true;
            }
            let (Some(&mn), Some(&mx)) = (s.min_opt(), s.max_opt()) else {
                return true;
            };
            let Ok(v) = pred.val.parse::<i64>() else {
                return true;
            };
            match pred.op {
                Op::Eq => v >= mn && v <= mx,
                Op::Ne => !(mn == mx && mn == v),
                Op::Lt => mn < v,
                Op::Le => mn <= v,
                Op::Gt => mx > v,
                Op::Ge => mx >= v,
            }
        }
        Statistics::Double(s) => {
            // Never prune `!=` on floating-point because Statistics has no `nan_count == 0`.
            if matches!(pred.op, Op::Ne) {
                return true;
            }
            let (Some(&mn), Some(&mx)) = (s.min_opt(), s.max_opt()) else {
                return true;
            };
            if mn.is_nan() || mx.is_nan() {
                return true;
            }
            let Ok(v) = pred.val.parse::<f64>() else {
                return true;
            };
            match pred.op {
                Op::Eq => v >= mn && v <= mx,
                Op::Ne => true,
                Op::Lt => mn < v,
                Op::Le => mn <= v,
                Op::Gt => mx > v,
                Op::Ge => mx >= v,
            }
        }
        Statistics::ByteArray(s) => {
            if is_non_lex_bytes_col(col) {
                return true;
            }
            let (Some(mn), Some(mx)) = (s.min_opt(), s.max_opt()) else {
                return true;
            };
            let v = pred.val.as_bytes();
            let mn_b = mn.data();
            let mx_b = mx.data();
            match pred.op {
                Op::Eq => v >= mn_b && v <= mx_b,
                Op::Ne => !(mn_b == mx_b && mn_b == v),
                Op::Lt => mn_b < v,
                Op::Le => mn_b <= v,
                Op::Gt => mx_b > v,
                Op::Ge => mx_b >= v,
            }
        }
        _ => true,
    }
}

fn find_col(cols: &[Arc<ColumnDescriptor>], name: &str) -> Result<usize, String> {
    cols.iter()
        .position(|c| c.name() == name)
        .ok_or_else(|| format!("column not found: {name}"))
}

fn cmd_info(path: &str) -> Result<(), String> {
    let file = File::open(path).map_err(|e| e.to_string())?;
    let reader = SerializedFileReader::new(file).map_err(|e| e.to_string())?;
    let meta = reader.metadata();
    let fm = meta.file_metadata();
    let schema = fm.schema_descr();
    println!(
        "rows={} row_groups={} columns={} version={}",
        fm.num_rows(),
        meta.num_row_groups(),
        schema.num_columns(),
        fm.version()
    );
    for col in schema.columns() {
        let rep = col.self_type().get_basic_info().repetition();
        let rep_s = match rep {
            parquet::basic::Repetition::REQUIRED => "REQUIRED",
            parquet::basic::Repetition::OPTIONAL => "OPTIONAL",
            parquet::basic::Repetition::REPEATED => "REPEATED",
        };
        println!("col={} type={} rep={}", col.name(), col.physical_type(), rep_s);
    }
    Ok(())
}

fn cmd_count(path: &str) -> Result<(), String> {
    let file = File::open(path).map_err(|e| e.to_string())?;
    let reader = SerializedFileReader::new(file).map_err(|e| e.to_string())?;
    println!("count={}", reader.metadata().file_metadata().num_rows());
    Ok(())
}

fn run_sum_with_reader<R: ChunkReader + 'static>(reader_src: R, col_name: &str) -> Result<(), String> {
    let builder = ParquetRecordBatchReaderBuilder::try_new(reader_src).map_err(|e| e.to_string())?;
    let pschema = builder.parquet_schema();
    let col_idx = find_col(pschema.columns(), col_name)?;
    let ptype = pschema.column(col_idx).physical_type();
    let mask = ProjectionMask::leaves(pschema, [col_idx]);
    let reader = builder
        .with_projection(mask)
        .with_batch_size(65536)
        .build()
        .map_err(|e| e.to_string())?;
    let mut count: u64 = 0;
    let mut sum: i128 = 0;
    for batch_res in reader {
        let batch = batch_res.map_err(|e| e.to_string())?;
        let arr = batch.column(0);
        match ptype {
            PhysicalType::INT64 => {
                let (c, s) = sum_i64_array_exact(arr.as_primitive::<Int64Type>());
                count += c;
                sum += s;
            }
            PhysicalType::INT32 => {
                let (c, s) = sum_i32_array_exact(arr.as_primitive::<Int32Type>());
                count += c;
                sum += s;
            }
            _ => return Err(format!("unsupported sum type: {ptype}")),
        }
    }
    println!("col={col_name} count={count} sum={sum}");
    Ok(())
}

fn cmd_sum(path: &str, col_name: &str, io_mode: IoMode) -> Result<(), String> {
    match io_mode {
        IoMode::Pooled => run_sum_with_reader(PooledFileReader::open(path)?, col_name),
        IoMode::File => run_sum_with_reader(File::open(path).map_err(|e| e.to_string())?, col_name),
        IoMode::Bytes => {
            let mut file = File::open(path).map_err(|e| e.to_string())?;
            let len = file.metadata().map_err(|e| e.to_string())?.len() as usize;
            let mut buf = Vec::with_capacity(len);
            file.read_to_end(&mut buf).map_err(|e| e.to_string())?;
            run_sum_with_reader(Bytes::from(buf), col_name)
        }
    }
}

fn run_stats_with_reader<R: ChunkReader + 'static>(
    reader_src: R,
    name: &str,
) -> Result<(), String> {
    let builder = ParquetRecordBatchReaderBuilder::try_new(reader_src).map_err(|e| e.to_string())?;
    let pschema = builder.parquet_schema();
    let col_idx = find_col(pschema.columns(), name)?;
    let ptype = pschema.column(col_idx).physical_type();
    let mask = ProjectionMask::leaves(pschema, [col_idx]);
    let reader = builder
        .with_projection(mask)
        .with_batch_size(65536)
        .build()
        .map_err(|e| e.to_string())?;
    let mut count: u64 = 0;
    let mut nulls: u64 = 0;
    match ptype {
        PhysicalType::INT64 => {
            let mut mn: Option<i64> = None;
            let mut mx: Option<i64> = None;
            for b in reader {
                let b = b.map_err(|e| e.to_string())?;
                let a = b.column(0).as_primitive::<Int64Type>();
                let nc = a.null_count() as u64;
                nulls += nc;
                count += a.len() as u64 - nc;
                if let Some(lo) = arr_min(a) {
                    mn = Some(mn.map_or(lo, |c| c.min(lo)));
                }
                if let Some(hi) = arr_max(a) {
                    mx = Some(mx.map_or(hi, |c| c.max(hi)));
                }
            }
            match (mn, mx) {
                (Some(lo), Some(hi)) => println!("col={name} count={count} nulls={nulls} min={lo} max={hi}"),
                _ => println!("col={name} count=0 nulls={nulls} min=null max=null"),
            }
        }
        PhysicalType::INT32 => {
            let mut mn: Option<i32> = None;
            let mut mx: Option<i32> = None;
            for b in reader {
                let b = b.map_err(|e| e.to_string())?;
                let a = b.column(0).as_primitive::<Int32Type>();
                let nc = a.null_count() as u64;
                nulls += nc;
                count += a.len() as u64 - nc;
                if let Some(lo) = arr_min(a) {
                    mn = Some(mn.map_or(lo, |c| c.min(lo)));
                }
                if let Some(hi) = arr_max(a) {
                    mx = Some(mx.map_or(hi, |c| c.max(hi)));
                }
            }
            match (mn, mx) {
                (Some(lo), Some(hi)) => println!("col={name} count={count} nulls={nulls} min={lo} max={hi}"),
                _ => println!("col={name} count=0 nulls={nulls} min=null max=null"),
            }
        }
        PhysicalType::BYTE_ARRAY => {
            let mut mn: Option<Vec<u8>> = None;
            let mut mx: Option<Vec<u8>> = None;
            for b in reader {
                let b = b.map_err(|e| e.to_string())?;
                let col = b.column(0);
                nulls += col.null_count() as u64;
                if let Some(a) = col.as_string_opt::<i32>() {
                    for s in a.iter().flatten() {
                        count += 1;
                        let sb = s.as_bytes();
                        if mn.as_deref().map_or(true, |c| sb < c) {
                            mn = Some(sb.to_vec());
                        }
                        if mx.as_deref().map_or(true, |c| sb > c) {
                            mx = Some(sb.to_vec());
                        }
                    }
                } else if let Some(a) = col.as_binary_opt::<i32>() {
                    for sb in a.iter().flatten() {
                        count += 1;
                        if mn.as_deref().map_or(true, |c| sb < c) {
                            mn = Some(sb.to_vec());
                        }
                        if mx.as_deref().map_or(true, |c| sb > c) {
                            mx = Some(sb.to_vec());
                        }
                    }
                } else {
                    return Err("unsupported byte array arrow type".to_string());
                }
            }
            match (mn, mx) {
                (Some(lo), Some(hi)) => println!(
                    "col={name} count={count} nulls={nulls} min={} max={}",
                    String::from_utf8_lossy(&lo),
                    String::from_utf8_lossy(&hi)
                ),
                _ => println!("col={name} count=0 nulls={nulls} min=null max=null"),
            }
        }
        _ => return Err(format!("unsupported stats type: {ptype}")),
    }
    Ok(())
}

fn cmd_stats(path: &str, col_name: Option<&str>, io_mode: IoMode) -> Result<(), String> {
    let Some(name) = col_name else {
        let file = File::open(path).map_err(|e| e.to_string())?;
        let reader = SerializedFileReader::new(file).map_err(|e| e.to_string())?;
        let meta = reader.metadata();
        for (rg_i, rg) in meta.row_groups().iter().enumerate() {
            println!("rg={rg_i} rows={} bytes={}", rg.num_rows(), rg.total_byte_size());
        }
        return Ok(());
    };
    match io_mode {
        IoMode::Pooled => run_stats_with_reader(PooledFileReader::open(path)?, name),
        IoMode::File => run_stats_with_reader(File::open(path).map_err(|e| e.to_string())?, name),
        IoMode::Bytes => {
            let buf = std::fs::read(path).map_err(|e| e.to_string())?;
            run_stats_with_reader(Bytes::from(buf), name)
        }
    }
}

fn resolve_typed_val(ptype: PhysicalType, val_s: &str) -> Result<TypedVal, String> {
    match ptype {
        PhysicalType::INT32 => Ok(TypedVal::Int32(
            val_s.parse::<i32>().map_err(|_| format!("bad i32: {val_s}"))?,
        )),
        PhysicalType::INT64 => Ok(TypedVal::Int64(
            val_s.parse::<i64>().map_err(|_| format!("bad i64: {val_s}"))?,
        )),
        PhysicalType::DOUBLE => Ok(TypedVal::Float64(
            val_s.parse::<f64>().map_err(|_| format!("bad f64: {val_s}"))?,
        )),
        PhysicalType::BYTE_ARRAY => Ok(TypedVal::Bytes(val_s.as_bytes().to_vec())),
        _ => Err(format!("unsupported predicate type: {ptype}")),
    }
}

fn run_filter_sum_with_reader<R: ChunkReader + 'static>(
    reader_src: R,
    preds: &[Predicate],
    sum_cols: &[String],
    filter_mode: FilterMode,
) -> Result<(), String> {
    let builder = ParquetRecordBatchReaderBuilder::try_new(reader_src).map_err(|e| e.to_string())?;
    let meta = builder.metadata().clone();
    let pschema = builder.parquet_schema();
    let col_orders = meta.file_metadata().column_orders();

    let mut pred_indices = Vec::with_capacity(preds.len());
    let mut typed_vals = Vec::with_capacity(preds.len());
    for p in preds {
        let ci = find_col(pschema.columns(), &p.col)?;
        pred_indices.push(ci);
        typed_vals.push(resolve_typed_val(pschema.column(ci).physical_type(), &p.val)?);
    }
    let mut sum_indices = Vec::with_capacity(sum_cols.len());
    for s in sum_cols {
        sum_indices.push(find_col(pschema.columns(), s)?);
    }

    // Sound row-group statistics pruning matching bparquet.
    let mut keep_rgs = Vec::new();
    for (rg_i, rg) in meta.row_groups().iter().enumerate() {
        let mut ok = true;
        for (p, &ci) in preds.iter().zip(pred_indices.iter()) {
            if let Some(st) = rg.column(ci).statistics() {
                let co = col_orders.and_then(|orders| orders.get(ci));
                if !stats_can_match(st, rg.num_rows(), pschema.column(ci).as_ref(), co, p) {
                    ok = false;
                    break;
                }
            }
        }
        if ok {
            keep_rgs.push(rg_i);
        }
    }

    let mut count: u64 = 0;
    let mut sums: Vec<i128> = vec![0; sum_cols.len()];
    let mut has_val: Vec<bool> = vec![false; sum_cols.len()];

    if filter_mode == FilterMode::RowFilter || preds.is_empty() {
        let mut filters: Vec<Box<dyn parquet::arrow::arrow_reader::ArrowPredicate>> = Vec::new();
        for ((p, &ci), tv) in preds.iter().zip(pred_indices.iter()).zip(typed_vals.into_iter()) {
            let mask = ProjectionMask::leaves(&pschema, [ci]);
            let op = p.op;
            filters.push(Box::new(ArrowPredicateFn::new(mask, move |batch| {
                eval_pred_col(batch.column(0).as_ref(), op, &tv)
            })));
        }
        let proj_mask = ProjectionMask::leaves(&pschema, sum_indices.iter().copied());
        let mut b = builder
            .with_row_groups(keep_rgs)
            .with_projection(proj_mask)
            .with_batch_size(65536);
        if !filters.is_empty() {
            b = b.with_row_filter(RowFilter::new(filters));
        }
        let reader = b.build().map_err(|e| e.to_string())?;
        for batch_res in reader {
            let batch = batch_res.map_err(|e| e.to_string())?;
            count += batch.num_rows() as u64;
            for (i, sname) in sum_cols.iter().enumerate() {
                let col = batch
                    .column_by_name(sname)
                    .ok_or_else(|| format!("missing projected col {sname}"))?;
                match col.data_type() {
                    DataType::Int64 => {
                        let (c, s) = sum_i64_array_exact(col.as_primitive::<Int64Type>());
                        if c > 0 {
                            sums[i] += s;
                            has_val[i] = true;
                        }
                    }
                    DataType::Int32 => {
                        let (c, s) = sum_i32_array_exact(col.as_primitive::<Int32Type>());
                        if c > 0 {
                            sums[i] += s;
                            has_val[i] = true;
                        }
                    }
                    dt => return Err(format!("unsupported sum col type {dt}")),
                }
            }
        }
    } else {
        // Projection + vectorized arrow-ord/arrow-arith/arrow-select filter path.
        let mut all_leaves: Vec<usize> = pred_indices.clone();
        all_leaves.extend_from_slice(&sum_indices);
        all_leaves.sort_unstable();
        all_leaves.dedup();
        let proj_mask = ProjectionMask::leaves(&pschema, all_leaves);
        let reader = builder
            .with_row_groups(keep_rgs)
            .with_projection(proj_mask)
            .with_batch_size(65536)
            .build()
            .map_err(|e| e.to_string())?;
        let mut pred_pos: Option<Vec<usize>> = None;
        let mut sum_pos: Option<Vec<usize>> = None;
        for batch_res in reader {
            let batch = batch_res.map_err(|e| e.to_string())?;
            let schema = batch.schema();
            let ppos = match &pred_pos {
                Some(v) => v,
                None => {
                    let mut v = Vec::with_capacity(preds.len());
                    for p in preds {
                        v.push(schema.index_of(&p.col).map_err(|e| e.to_string())?);
                    }
                    pred_pos = Some(v);
                    pred_pos.as_ref().unwrap()
                }
            };
            let spos = match &sum_pos {
                Some(v) => v,
                None => {
                    let mut v = Vec::with_capacity(sum_cols.len());
                    for s in sum_cols {
                        v.push(schema.index_of(s).map_err(|e| e.to_string())?);
                    }
                    sum_pos = Some(v);
                    sum_pos.as_ref().unwrap()
                }
            };
            let mut mask = eval_pred_col(batch.column(ppos[0]).as_ref(), preds[0].op, &typed_vals[0])
                .map_err(|e| e.to_string())?;
            for k in 1..preds.len() {
                if mask.true_count() == 0 {
                    break;
                }
                let next = eval_pred_col(batch.column(ppos[k]).as_ref(), preds[k].op, &typed_vals[k])
                    .map_err(|e| e.to_string())?;
                mask = arr_and(&mask, &next).map_err(|e| e.to_string())?;
            }
            let matched = mask.true_count() as u64;
            if matched == 0 {
                continue;
            }
            count += matched;
            for (i, &si) in spos.iter().enumerate() {
                let filtered = arr_filter(batch.column(si).as_ref(), &mask)
                    .map_err(|e| e.to_string())?;
                match filtered.data_type() {
                    DataType::Int64 => {
                        let (c, s) = sum_i64_array_exact(filtered.as_primitive::<Int64Type>());
                        if c > 0 {
                            sums[i] += s;
                            has_val[i] = true;
                        }
                    }
                    DataType::Int32 => {
                        let (c, s) = sum_i32_array_exact(filtered.as_primitive::<Int32Type>());
                        if c > 0 {
                            sums[i] += s;
                            has_val[i] = true;
                        }
                    }
                    dt => return Err(format!("unsupported sum col type {dt}")),
                }
            }
        }
    }

    print!("count={count}");
    for (i, sname) in sum_cols.iter().enumerate() {
        if has_val[i] {
            print!(" {sname}={}", sums[i]);
        } else {
            print!(" {sname}=null");
        }
    }
    println!();
    Ok(())
}

fn cmd_filter_sum(
    path: &str,
    preds: &[Predicate],
    sum_cols: &[String],
    io_mode: IoMode,
    filter_mode: FilterMode,
) -> Result<(), String> {
    match io_mode {
        IoMode::Pooled => {
            run_filter_sum_with_reader(PooledFileReader::open(path)?, preds, sum_cols, filter_mode)
        }
        IoMode::File => run_filter_sum_with_reader(
            File::open(path).map_err(|e| e.to_string())?,
            preds,
            sum_cols,
            filter_mode,
        ),
        IoMode::Bytes => {
            let buf = std::fs::read(path).map_err(|e| e.to_string())?;
            run_filter_sum_with_reader(Bytes::from(buf), preds, sum_cols, filter_mode)
        }
    }
}

fn parse_io_mode(s: &str) -> Result<IoMode, String> {
    match s {
        "pooled" => Ok(IoMode::Pooled),
        "file" => Ok(IoMode::File),
        "bytes" => Ok(IoMode::Bytes),
        _ => Err(format!("unknown --io mode: {s} (expected pooled|file|bytes)")),
    }
}

fn parse_filter_mode(s: &str) -> Result<FilterMode, String> {
    match s {
        "row-filter" => Ok(FilterMode::RowFilter),
        "proj-filter" => Ok(FilterMode::ProjFilter),
        _ => Err(format!(
            "unknown --filter-mode: {s} (expected row-filter|proj-filter)"
        )),
    }
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.is_empty() {
        eprintln!("usage: rparquet <info|count|sum|stats|filter-sum> ...");
        process::exit(2);
    }
    let res = match args[0].as_str() {
        "info" => {
            let file = args.iter().skip(1).find(|a| !a.starts_with("--"));
            match file {
                Some(f) => cmd_info(f),
                None => Err("usage: rparquet info <file>".into()),
            }
        }
        "count" => {
            let file = args.iter().skip(1).find(|a| !a.starts_with("--"));
            match file {
                Some(f) => cmd_count(f),
                None => Err("usage: rparquet count <file>".into()),
            }
        }
        "sum" => {
            let mut col = None;
            let mut file = None;
            let mut io_mode = IoMode::File;
            let mut i = 1;
            let mut err = None;
            while i < args.len() {
                if args[i] == "--col" && i + 1 < args.len() {
                    col = Some(args[i + 1].as_str());
                    i += 2;
                } else if args[i] == "--io" && i + 1 < args.len() {
                    match parse_io_mode(&args[i + 1]) {
                        Ok(m) => io_mode = m,
                        Err(e) => { err = Some(e); break; }
                    }
                    i += 2;
                } else {
                    file = Some(args[i].as_str());
                    i += 1;
                }
            }
            if let Some(e) = err {
                Err(e)
            } else {
                match (file, col) {
                    (Some(f), Some(c)) => cmd_sum(f, c, io_mode),
                    _ => Err("usage: rparquet sum --col <name> [--io pooled|file|bytes] <file>".into()),
                }
            }
        }
        "stats" => {
            let mut col = None;
            let mut file = None;
            let mut io_mode = IoMode::File;
            let mut i = 1;
            let mut err = None;
            while i < args.len() {
                if args[i] == "--col" && i + 1 < args.len() {
                    col = Some(args[i + 1].as_str());
                    i += 2;
                } else if args[i] == "--io" && i + 1 < args.len() {
                    match parse_io_mode(&args[i + 1]) {
                        Ok(m) => io_mode = m,
                        Err(e) => { err = Some(e); break; }
                    }
                    i += 2;
                } else {
                    file = Some(args[i].as_str());
                    i += 1;
                }
            }
            if let Some(e) = err {
                Err(e)
            } else {
                match file {
                    Some(f) => cmd_stats(f, col, io_mode),
                    None => Err("usage: rparquet stats [--col <name>] <file>".into()),
                }
            }
        }
        "filter-sum" => {
            let mut preds = Vec::new();
            let mut sum_cols = Vec::new();
            let mut file = None;
            let mut io_mode = IoMode::File;
            let mut filter_mode = FilterMode::ProjFilter;
            let mut i = 1;
            let mut err = None;
            while i < args.len() {
                if args[i] == "--where" && i + 1 < args.len() {
                    match parse_pred(&args[i + 1]) {
                        Ok(p) => preds.push(p),
                        Err(e) => { err = Some(e); break; }
                    }
                    i += 2;
                } else if args[i] == "--sum" && i + 1 < args.len() {
                    sum_cols.push(args[i + 1].clone());
                    i += 2;
                } else if args[i] == "--io" && i + 1 < args.len() {
                    match parse_io_mode(&args[i + 1]) {
                        Ok(m) => io_mode = m,
                        Err(e) => { err = Some(e); break; }
                    }
                    i += 2;
                } else if args[i] == "--filter-mode" && i + 1 < args.len() {
                    match parse_filter_mode(&args[i + 1]) {
                        Ok(m) => filter_mode = m,
                        Err(e) => { err = Some(e); break; }
                    }
                    i += 2;
                } else if args[i] == "--query" && i + 1 < args.len() {
                    match args[i + 1].as_str() {
                        "q1" => {
                            preds.push(Predicate { col: "vendor".into(), op: Op::Eq, val: "3".into() });
                            preds.push(Predicate { col: "flag".into(), op: Op::Eq, val: "1".into() });
                            sum_cols.push("amount_cents".into());
                            sum_cols.push("tip_cents".into());
                        }
                        "q2" => {
                            preds.push(Predicate { col: "distance".into(), op: Op::Gt, val: "10.0".into() });
                            preds.push(Predicate { col: "amount_cents".into(), op: Op::Ge, val: "2500".into() });
                            sum_cols.push("amount_cents".into());
                            sum_cols.push("tip_cents".into());
                        }
                        other => {
                            err = Some(format!("unknown query {other}"));
                            break;
                        }
                    }
                    i += 2;
                } else {
                    file = Some(args[i].as_str());
                    i += 1;
                }
            }
            if preds.is_empty() && sum_cols.is_empty() {
                preds.push(Predicate { col: "vendor".into(), op: Op::Eq, val: "3".into() });
                preds.push(Predicate { col: "flag".into(), op: Op::Eq, val: "1".into() });
                sum_cols.push("amount_cents".into());
                sum_cols.push("tip_cents".into());
            }
            if let Some(e) = err {
                Err(e)
            } else {
                match file {
                    Some(f) => cmd_filter_sum(f, &preds, &sum_cols, io_mode, filter_mode),
                    None => Err("usage: rparquet filter-sum <file> [--where ...] [--sum ...]".into()),
                }
            }
        }
        other => Err(format!("unknown command: {other}")),
    };
    if let Err(e) = res {
        eprintln!("error: {e}");
        process::exit(1);
    }
}