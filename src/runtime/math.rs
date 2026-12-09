//! High-performance numerical vector and dense matrix kernels for SUB.
//!
//! Uses 4-way unrolled accumulators for auto-vectorization, Welford's
//! single-pass numerically stable variance, max-shifted softmax, and
//! cache-friendly i-p-j matrix multiplication.

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct VecStats {
    pub min: f64,
    pub max: f64,
    pub sum: f64,
    pub mean: f64,
    pub stddev: f64,
    pub count: usize,
}

/// 4-way unrolled dot product for SIMD-friendly accumulation.
#[inline]
pub fn vec_dot(a: &[f64], b: &[f64]) -> f64 {
    let n = a.len().min(b.len());
    let mut s0 = 0.0f64;
    let mut s1 = 0.0f64;
    let mut s2 = 0.0f64;
    let mut s3 = 0.0f64;
    let mut i = 0usize;
    while i + 4 <= n {
        s0 += a[i] * b[i];
        s1 += a[i + 1] * b[i + 1];
        s2 += a[i + 2] * b[i + 2];
        s3 += a[i + 3] * b[i + 3];
        i += 4;
    }
    let mut sum = (s0 + s1) + (s2 + s3);
    while i < n {
        sum += a[i] * b[i];
        i += 1;
    }
    sum
}

/// Numerically stable scaled Euclidean (L2) norm avoiding overflow/underflow.
#[inline]
pub fn vec_norm(a: &[f64]) -> f64 {
    if a.is_empty() {
        return 0.0;
    }
    let mut max_abs = 0.0f64;
    for &x in a {
        let ax = x.abs();
        if ax > max_abs {
            max_abs = ax;
        }
    }
    if max_abs == 0.0 || !max_abs.is_finite() {
        return max_abs;
    }
    let inv = 1.0 / max_abs;
    let mut acc = 0.0f64;
    for &x in a {
        let scaled = x * inv;
        acc += scaled * scaled;
    }
    max_abs * acc.sqrt()
}

/// Cosine similarity in [-1.0, 1.0]; returns 0.0 if either vector is zero.
#[inline]
pub fn vec_cosine(a: &[f64], b: &[f64]) -> f64 {
    let n = a.len().min(b.len());
    if n == 0 {
        return 0.0;
    }
    let dot = vec_dot(&a[..n], &b[..n]);
    let na = vec_norm(&a[..n]);
    let nb = vec_norm(&b[..n]);
    let denom = na * nb;
    if denom == 0.0 {
        0.0
    } else {
        dot / denom
    }
}

/// Numerically stable max-shifted softmax.
pub fn vec_softmax(src: &[f64], dst: &mut [f64]) {
    let n = src.len().min(dst.len());
    if n == 0 {
        return;
    }
    let mut max_v = src[0];
    for &x in &src[1..n] {
        if x > max_v {
            max_v = x;
        }
    }
    let mut sum = 0.0f64;
    for i in 0..n {
        let e = (src[i] - max_v).exp();
        dst[i] = e;
        sum += e;
    }
    if sum > 0.0 {
        let inv = 1.0 / sum;
        for d in &mut dst[..n] {
            *d *= inv;
        }
    }
}

/// Single-pass Welford statistics (min, max, sum, mean, population stddev).
pub fn vec_stats(a: &[f64]) -> VecStats {
    if a.is_empty() {
        return VecStats::default();
    }
    let mut min = a[0];
    let mut max = a[0];
    let mut sum = 0.0f64;
    let mut mean = 0.0f64;
    let mut m2 = 0.0f64;

    for (idx, &x) in a.iter().enumerate() {
        if x < min {
            min = x;
        }
        if x > max {
            max = x;
        }
        sum += x;
        let k = (idx + 1) as f64;
        let delta = x - mean;
        mean += delta / k;
        let delta2 = x - mean;
        m2 += delta * delta2;
    }

    let variance = m2 / (a.len() as f64);
    VecStats {
        min,
        max,
        sum,
        mean,
        stddev: if variance > 0.0 { variance.sqrt() } else { 0.0 },
        count: a.len(),
    }
}

/// Cache-friendly row-major dense matrix multiply: C[m x n] = A[m x k] * B[k x n].
pub fn matmul(a: &[f64], b: &[f64], c: &mut [f64], m: usize, k: usize, n: usize) {
    if m == 0 || k == 0 || n == 0 {
        return;
    }
    if a.len() < m.saturating_mul(k)
        || b.len() < k.saturating_mul(n)
        || c.len() < m.saturating_mul(n)
    {
        return;
    }
    for v in &mut c[..m * n] {
        *v = 0.0;
    }
    for i in 0..m {
        let a_row = &a[i * k..(i + 1) * k];
        let c_row = &mut c[i * n..(i + 1) * n];
        for p in 0..k {
            let a_ip = a_row[p];
            if a_ip == 0.0 {
                continue;
            }
            let b_row = &b[p * n..(p + 1) * n];
            for j in 0..n {
                c_row[j] += a_ip * b_row[j];
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn vector_ops_and_softmax() {
        let a = [1.0, 2.0, 3.0, 4.0, 5.0];
        let b = [5.0, 4.0, 3.0, 2.0, 1.0];
        assert!((vec_dot(&a, &b) - 35.0).abs() < 1e-12);
        assert!((vec_norm(&[3.0, 4.0]) - 5.0).abs() < 1e-12);
        assert!((vec_cosine(&[1.0, 0.0], &[1.0, 0.0]) - 1.0).abs() < 1e-12);
        assert!((vec_cosine(&[1.0, 0.0], &[0.0, 1.0]) - 0.0).abs() < 1e-12);

        let mut sm = [0.0; 3];
        vec_softmax(&[1.0, 2.0, 3.0], &mut sm);
        let total: f64 = sm.iter().sum();
        assert!((total - 1.0).abs() < 1e-12);
        assert!(sm[2] > sm[1] && sm[1] > sm[0]);

        let st = vec_stats(&[2.0, 4.0, 4.0, 4.0, 5.0, 5.0, 7.0, 9.0]);
        assert_eq!(st.count, 8);
        assert!((st.mean - 5.0).abs() < 1e-12);
        assert!((st.stddev - 2.0).abs() < 1e-12);
    }

    #[test]
    fn dense_matmul_correctness() {
        // [1 2 3]   [7  8 ]   [ 58  64]
        // [4 5 6] * [9  10] = [139 154]
        //           [11 12]
        let a = [1.0, 2.0, 3.0, 4.0, 5.0, 6.0];
        let b = [7.0, 8.0, 9.0, 10.0, 11.0, 12.0];
        let mut c = [0.0; 4];
        matmul(&a, &b, &mut c, 2, 3, 2);
        assert_eq!(c, [58.0, 64.0, 139.0, 154.0]);
    }
}
