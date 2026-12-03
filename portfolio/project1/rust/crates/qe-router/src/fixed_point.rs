const POW10: [i64; 9] = [
    1,
    10,
    100,
    1_000,
    10_000,
    100_000,
    1_000_000,
    10_000_000,
    100_000_000,
];

// Parses an ASCII decimal string directly into 1e8-scaled fixed-point i64 (zero f64 rounding).
#[inline]
pub fn parse_fixed_point_1e8(s: &str) -> Option<i64> {
    let bytes = s.as_bytes();
    if bytes.is_empty() {
        return None;
    }

    let mut i = 0usize;
    let negative = if bytes[0] == b'-' {
        i = 1;
        true
    } else if bytes[0] == b'+' {
        i = 1;
        false
    } else {
        false
    };

    if i >= bytes.len() {
        return None;
    }

    let mut int_part: i64 = 0;
    let mut frac_part: i64 = 0;
    let mut frac_digits: usize = 0;
    let mut seen_dot = false;
    let mut seen_digit = false;

    while i < bytes.len() {
        let b = bytes[i];
        if b == b'.' {
            if seen_dot {
                return None;
            }
            seen_dot = true;
        } else if b.is_ascii_digit() {
            seen_digit = true;
            let d = (b - b'0') as i64;
            if !seen_dot {
                int_part = int_part.checked_mul(10)?.checked_add(d)?;
            } else if frac_digits < 8 {
                frac_part = frac_part * 10 + d;
                frac_digits += 1;
            }
        } else {
            return None;
        }
        i += 1;
    }

    if !seen_digit {
        return None;
    }

    let scaled = int_part.checked_mul(POW10[8])?.checked_add(frac_part * POW10[8 - frac_digits])?;
    if negative {
        scaled.checked_neg()
    } else {
        Some(scaled)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_exact_decimals_without_float_drift() {
        assert_eq!(parse_fixed_point_1e8("90123.45"), Some(9_012_345_000_000));
        assert_eq!(parse_fixed_point_1e8("0.00000001"), Some(1));
        assert_eq!(parse_fixed_point_1e8("100"), Some(10_000_000_000));
        assert_eq!(parse_fixed_point_1e8("-12.345"), Some(-1_234_500_000));
        assert_eq!(parse_fixed_point_1e8("0.1234567899"), Some(12_345_678));
        assert_eq!(parse_fixed_point_1e8(""), None);
        assert_eq!(parse_fixed_point_1e8("1.2.3"), None);
        assert_eq!(parse_fixed_point_1e8("12a"), None);
    }
}