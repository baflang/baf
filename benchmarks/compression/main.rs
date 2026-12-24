use flate2::{Compression, read, write};
use std::io::{Read, Write};
use std::time::Instant;

const DEFLATE_LEVEL: u32 = 6;
const ZSTD_LEVEL: i32 = 3;

/// The reference implementation, from the system's libzstd.
mod zstd {
    use std::ffi::{c_int, c_uint, c_void};

    const CHECKSUM_FLAG: c_int = 201;
    const COMPRESSION_LEVEL: c_int = 100;

    #[link(name = "zstd")]
    unsafe extern "C" {
        fn ZSTD_createCCtx() -> *mut c_void;
        fn ZSTD_CCtx_setParameter(context: *mut c_void, parameter: c_int, value: c_int) -> usize;
        fn ZSTD_compress2(
            context: *mut c_void,
            out: *mut u8,
            out_size: usize,
            data: *const u8,
            size: usize,
        ) -> usize;
        fn ZSTD_createDCtx() -> *mut c_void;
        fn ZSTD_decompressDCtx(
            context: *mut c_void,
            out: *mut u8,
            out_size: usize,
            data: *const u8,
            size: usize,
        ) -> usize;
        fn ZSTD_isError(code: usize) -> c_uint;
    }

    fn check(code: usize) -> usize {
        assert!(unsafe { ZSTD_isError(code) } == 0, "libzstd failed");
        code
    }

    // The contexts live as long as the program.
    pub struct Encoder(*mut c_void);

    impl Encoder {
        pub fn new(level: i32) -> Self {
            unsafe {
                let context = ZSTD_createCCtx();
                assert!(!context.is_null());
                check(ZSTD_CCtx_setParameter(context, COMPRESSION_LEVEL, level));
                check(ZSTD_CCtx_setParameter(context, CHECKSUM_FLAG, 1));
                Self(context)
            }
        }

        pub fn encode(&mut self, data: &[u8], out: &mut [u8]) -> usize {
            check(unsafe {
                ZSTD_compress2(
                    self.0,
                    out.as_mut_ptr(),
                    out.len(),
                    data.as_ptr(),
                    data.len(),
                )
            })
        }
    }

    pub struct Decoder(*mut c_void);

    impl Decoder {
        pub fn new() -> Self {
            let context = unsafe { ZSTD_createDCtx() };
            assert!(!context.is_null());
            Self(context)
        }

        pub fn decode(&mut self, data: &[u8], out: &mut [u8]) -> usize {
            check(unsafe {
                ZSTD_decompressDCtx(
                    self.0,
                    out.as_mut_ptr(),
                    out.len(),
                    data.as_ptr(),
                    data.len(),
                )
            })
        }
    }
}

fn read_into(mut reader: impl Read, out: &mut [u8]) -> usize {
    let mut total = 0;
    loop {
        let n = reader.read(&mut out[total..]).expect("decode");
        if n == 0 {
            return total;
        }
        total += n;
    }
}

/// Decodes data into out, which has room for one byte more than the payload.
/// flate2 has no way to reuse the decoders of all formats.
fn decode(format: &str, zstd: &mut zstd::Decoder, data: &[u8], out: &mut [u8]) -> usize {
    match format {
        "deflate" => read_into(read::DeflateDecoder::new(data), out),
        "gzip" => read_into(read::GzDecoder::new(data), out),
        "zlib" => read_into(read::ZlibDecoder::new(data), out),
        "zstd" => zstd.decode(data, out),
        _ => panic!("unknown format"),
    }
}

fn encode(format: &str, zstd: &mut zstd::Encoder, data: &[u8], out: &mut Vec<u8>) {
    let level = Compression::new(DEFLATE_LEVEL);
    out.clear();
    match format {
        "deflate" => {
            let mut w = write::DeflateEncoder::new(out, level);
            w.write_all(data).expect("encode");
            w.finish().expect("encode");
        }
        "gzip" => {
            let mut w = write::GzEncoder::new(out, level);
            w.write_all(data).expect("encode");
            w.finish().expect("encode");
        }
        "zlib" => {
            let mut w = write::ZlibEncoder::new(out, level);
            w.write_all(data).expect("encode");
            w.finish().expect("encode");
        }
        "zstd" => {
            out.resize(out.capacity(), 0);
            let size = zstd.encode(data, out);
            out.truncate(size);
        }
        _ => panic!("unknown format"),
    }
}

fn checksum(data: &[u8]) -> u64 {
    let mut hash = 0xcbf29ce484222325_u64;
    for &byte in data {
        hash = (hash ^ u64::from(byte)).wrapping_mul(1099511628211);
    }
    hash & 0x7fffffffffffffff
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    assert!(
        args.len() == 5,
        "usage: compression deflate|gzip|zlib|zstd compress|decompress passes fixtures"
    );
    let format = args[1].as_str();
    let passes: usize = args[3].parse().expect("invalid number of passes");
    let mut fixture = std::fs::read(format!("{}/payload.{format}", args[4])).expect("read fixture");
    let mut decoder = zstd::Decoder::new();
    let mut out = vec![0; 1 << 20];
    let size = decode(format, &mut decoder, &fixture, &mut out);
    let payload = out[..size].to_vec();

    let mut samples = vec![0; passes];
    let started;
    let elapsed;
    if args[2] == "compress" {
        let mut encoder = zstd::Encoder::new(ZSTD_LEVEL);
        let mut packed = Vec::with_capacity(1 << 20);
        started = Instant::now();
        for sample in &mut samples {
            let sample_started = Instant::now();
            encode(format, &mut encoder, &payload, &mut packed);
            *sample = sample_started.elapsed().as_nanos();
        }
        elapsed = started.elapsed().as_nanos();
        fixture = packed;
    } else {
        started = Instant::now();
        for sample in &mut samples {
            let sample_started = Instant::now();
            let size = decode(format, &mut decoder, &fixture, &mut out);
            *sample = sample_started.elapsed().as_nanos();
            assert!(
                size == payload.len(),
                "decompressed data has the wrong size"
            );
        }
        elapsed = started.elapsed().as_nanos();
    }

    let size = decode(format, &mut decoder, &fixture, &mut out);
    assert!(
        out[..size] == payload[..],
        "round trip did not return the payload"
    );
    println!(
        "{} {} {elapsed} {}",
        checksum(&payload),
        passes * payload.len(),
        fixture.len()
    );
    for sample in samples {
        println!("{sample}");
    }
}
