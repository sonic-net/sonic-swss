use super::Payload;
use std::io::{self, Write};

/// Keep the original pieces until encoding succeeds. A poorly compressing
/// batch can then go through the same HTTPS path as an uncompressed request.
pub(super) fn encode(payload: Payload, level: i32) -> io::Result<(Payload, bool)> {
    let mut output = Output {
        // Fast levels commonly land just over half of the FOR32 stream.
        // Avoid repeated growth and copies in every concurrent compressor.
        bytes: Vec::with_capacity(payload.size / 2),
        limit: payload.size.saturating_sub(1),
        exceeded: false,
    };
    let encoded = (|| {
        let mut encoder = zstd::stream::write::Encoder::new(&mut output, level)?;
        encoder.set_pledged_src_size(Some(payload.size as u64))?;
        for piece in &payload.pieces {
            encoder.write_all(piece)?;
        }
        encoder.finish().map(|_| ())
    })();
    if output.exceeded {
        return Ok((payload, false));
    }
    encoded?;
    Ok((
        Payload {
            layout: Vec::new(),
            size: output.bytes.len(),
            pieces: vec![output.bytes.into()],
            counts: payload.counts,
        },
        true,
    ))
}

struct Output {
    bytes: Vec<u8>,
    limit: usize,
    exceeded: bool,
}

impl Write for Output {
    fn write(&mut self, data: &[u8]) -> io::Result<usize> {
        let end = self.bytes.len() + data.len();
        if end > self.limit {
            self.exceeded = true;
            return Err(io::Error::other("compressed body is not smaller"));
        }
        let capacity = self.bytes.capacity();
        if end > capacity {
            let target = end.max(capacity.saturating_mul(2)).min(self.limit);
            self.bytes.reserve_exact(target - self.bytes.len());
        }
        self.bytes.extend_from_slice(data);
        Ok(data.len())
    }

    fn flush(&mut self) -> io::Result<()> {
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn keeps_original_bytes_if_encoding_would_increase_the_body() {
        let payload = Payload {
            layout: Vec::new(),
            pieces: vec![bytes::Bytes::from_static(&[42])],
            size: 1,
            counts: super::super::Counts::default(),
        };
        let (body, compressed) = encode(payload, 1).unwrap();
        assert!(!compressed);
        assert_eq!(body.size, 1);
        assert_eq!(&body.pieces[0][..], &[42]);
    }
}
