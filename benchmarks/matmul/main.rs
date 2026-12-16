const MATRIX_SIZE: usize = 640;

fn fill_matrices(a: &mut [f64], b: &mut [f64], n: usize) {
    for i in 0..n {
        let row = i * n;
        for j in 0..n {
            a[row + j] = ((i * 31 + j * 17) % 97) as f64 / 97.0;
            b[row + j] = ((i * 13 + j * 29) % 89) as f64 / 89.0;
        }
    }
}

fn multiply(a: &[f64], b: &[f64], c: &mut [f64], n: usize) {
    for i in 0..n {
        let row_a = i * n;
        let row_c = row_a;
        for k in 0..n {
            let aik = a[row_a + k];
            let row_b = k * n;
            for j in 0..n {
                c[row_c + j] += aik * b[row_b + j];
            }
        }
    }
}

fn main() {
    let n = MATRIX_SIZE;
    let total = n * n;
    let mut a = vec![0.0f64; total];
    let mut b = vec![0.0f64; total];
    let mut c = vec![0.0f64; total];

    fill_matrices(&mut a, &mut b, n);
    multiply(&a, &b, &mut c, n);

    let mut checksum = 0.0f64;
    for i in 0..n {
        checksum += c[i * n + i];
    }
    checksum += c[total - 1];
    println!("{:.4}", checksum);
}
