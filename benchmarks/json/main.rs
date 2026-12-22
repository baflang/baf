use serde::{Deserialize, Serialize};
use std::fmt::Write;
use std::time::Instant;

#[derive(Deserialize, Serialize)]
struct Payload {
    small: Record1,
    medium: Record8,
    wide: Record64,
}

#[derive(Deserialize, Serialize)]
struct Item {
    id: i32,
    name: String,
}

fn build_payload() -> Vec<u8> {
    let mut data = String::from(r#"{"small":"#);
    write_record(&mut data, 1);
    data.push_str(r#","medium":"#);
    write_record(&mut data, 8);
    data.push_str(r#","wide":"#);
    write_record(&mut data, 64);
    data.push('}');
    data.into_bytes()
}

fn write_record(data: &mut String, width: usize) {
    let values = [
        r#""Baf \"JSON\"\\codec""#,
        "1.25",
        "-123.125",
        "-127",
        "18446744073709551615",
        "true",
        r#"{"id":7,"name":"nested"}"#,
        r#"[{"id":8,"name":"first"},{"id":9,"name":"second"}]"#,
        "-32767",
        "-2147483647",
        "-9223372036854775807",
        "255",
        "65535",
        "4294967295",
        "[1,-2,3]",
        r#"["red","green","blue"]"#,
    ];
    data.push('{');
    for i in 0..width {
        if i > 0 {
            data.push(',');
        }
        write!(data, "\"f{}\":{}", 1000 + i, values[i % values.len()]).unwrap();
    }
    data.push('}');
}

fn encode_payload(payload: &Payload) -> Vec<u8> {
    serde_json::to_vec(payload).expect("encode payload")
}

fn decode_payload(data: &[u8]) -> Payload {
    serde_json::from_slice(data).expect("decode payload")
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
    assert!(args.len() == 2, "usage: json round-trips");
    let count: usize = args[1].parse().expect("invalid round-trip count");
    assert!(
        (1..=1_000_000).contains(&count),
        "round trips must be between 1 and 1000000"
    );

    let data = build_payload();
    let mut payload = decode_payload(&data);
    let mut samples = vec![0; count];
    let started = Instant::now();
    for sample in &mut samples {
        let round_trip_started = Instant::now();
        payload = decode_payload(&encode_payload(&payload));
        *sample = round_trip_started.elapsed().as_nanos();
    }
    let elapsed = started.elapsed().as_nanos();

    let encoded = encode_payload(&payload);
    assert!(
        encoded == data,
        "round-trip payload did not match the fixture"
    );
    println!("{} {count} {elapsed}", checksum(&encoded));
    for sample in samples {
        println!("{sample}");
    }
}

#[derive(Deserialize, Serialize)]
struct Record1 {
    f1000: String,
}

#[derive(Deserialize, Serialize)]
struct Record8 {
    f1000: String,
    f1001: f32,
    f1002: f64,
    f1003: i8,
    f1004: u64,
    f1005: bool,
    f1006: Item,
    f1007: Vec<Item>,
}

#[derive(Deserialize, Serialize)]
struct Record64 {
    f1000: String,
    f1001: f32,
    f1002: f64,
    f1003: i8,
    f1004: u64,
    f1005: bool,
    f1006: Item,
    f1007: Vec<Item>,
    f1008: i16,
    f1009: i32,
    f1010: i64,
    f1011: u8,
    f1012: u16,
    f1013: u32,
    f1014: Vec<i32>,
    f1015: Vec<String>,
    f1016: String,
    f1017: f32,
    f1018: f64,
    f1019: i8,
    f1020: u64,
    f1021: bool,
    f1022: Item,
    f1023: Vec<Item>,
    f1024: i16,
    f1025: i32,
    f1026: i64,
    f1027: u8,
    f1028: u16,
    f1029: u32,
    f1030: Vec<i32>,
    f1031: Vec<String>,
    f1032: String,
    f1033: f32,
    f1034: f64,
    f1035: i8,
    f1036: u64,
    f1037: bool,
    f1038: Item,
    f1039: Vec<Item>,
    f1040: i16,
    f1041: i32,
    f1042: i64,
    f1043: u8,
    f1044: u16,
    f1045: u32,
    f1046: Vec<i32>,
    f1047: Vec<String>,
    f1048: String,
    f1049: f32,
    f1050: f64,
    f1051: i8,
    f1052: u64,
    f1053: bool,
    f1054: Item,
    f1055: Vec<Item>,
    f1056: i16,
    f1057: i32,
    f1058: i64,
    f1059: u8,
    f1060: u16,
    f1061: u32,
    f1062: Vec<i32>,
    f1063: Vec<String>,
}
