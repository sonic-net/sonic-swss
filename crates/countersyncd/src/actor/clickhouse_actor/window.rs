//! Optional sender controls. A stream permit is separate from the INSERT slot:
//! delivering the last chunk to HTTP is not an acknowledgement from the server.
use super::{Config, InsertError};
use bytes::Bytes;
use hyper::rt::{Read, ReadBufCursor, Write};
use hyper_util::client::legacy::connect::{Connected, Connection};
use std::{
    io,
    os::fd::AsRawFd,
    pin::Pin,
    sync::Arc,
    task::{ready, Context, Poll},
};
use tokio::{
    net::TcpStream,
    sync::{OwnedSemaphorePermit, Semaphore},
};

pub(super) fn validate(cfg: &Config) -> Result<(), String> {
    if cfg
        .max_streaming_bodies
        .is_some_and(|n| !(1..=cfg.in_flight).contains(&n))
    {
        return Err("ClickHouse max_streaming_bodies must be in 1..=in_flight".into());
    }
    if cfg
        .tcp_notsent_lowat_bytes
        .is_some_and(|n| !(65536..=16777216).contains(&n))
    {
        return Err("ClickHouse tcp_notsent_lowat_bytes must be 64 KiB to 16 MiB".into());
    }
    if cfg
        .tcp_max_pacing_rate_bytes_per_second
        .is_some_and(|n| n == 0 || n > i32::MAX as u32)
    {
        return Err(
            "ClickHouse tcp_max_pacing_rate_bytes_per_second must be 1..=2147483647".into(),
        );
    }
    if cfg
        .tls_write_buffer_bytes
        .is_some_and(|n| !(32768..=524288).contains(&n))
    {
        return Err("ClickHouse tls_write_buffer_bytes must be 32 KiB to 512 KiB".into());
    }
    Ok(())
}

#[derive(Clone)]
pub(super) struct SendWindow(Option<Arc<Semaphore>>);

impl SendWindow {
    pub(super) fn new(max: Option<usize>) -> Self {
        Self(max.map(|n| Arc::new(Semaphore::new(n))))
    }

    /// Acquire inside the existing per-request timeout. Dropping the stream
    /// releases its permit even on an early HTTP error or cancelled request.
    pub(super) async fn acquire(&self, pieces: Vec<Bytes>) -> Result<Chunks, InsertError> {
        let permit = match &self.0 {
            Some(window) => Some(
                window
                    .clone()
                    .acquire_owned()
                    .await
                    .map_err(|_| InsertError::Fatal("ClickHouse send window closed".into()))?,
            ),
            None => None,
        };
        Ok(Chunks {
            pieces: pieces.into_iter(),
            permit,
        })
    }
}

pub(super) struct Chunks {
    pieces: std::vec::IntoIter<Bytes>,
    permit: Option<OwnedSemaphorePermit>,
}

impl Iterator for Chunks {
    type Item = io::Result<Bytes>;
    fn next(&mut self) -> Option<Self::Item> {
        let chunk = self.pieces.next();
        if self.pieces.len() == 0 {
            self.permit.take();
        }
        chunk.map(Ok)
    }
}

/// SO_SNDBUF covers all queued TCP memory; this watermark is just for bytes
/// not yet transmitted. Configure only the new ClickHouse connection.
pub(super) fn set_low_watermark(stream: &TcpStream, requested: u32) -> io::Result<()> {
    let fd = stream.as_raw_fd();
    let size = std::mem::size_of::<u32>() as libc::socklen_t;
    // SAFETY: the socket is borrowed, the argument is a live u32, and the
    // kernel copies it synchronously using the exact declared size.
    if unsafe {
        libc::setsockopt(
            fd,
            libc::IPPROTO_TCP,
            libc::TCP_NOTSENT_LOWAT,
            (&requested as *const u32).cast(),
            size,
        )
    } != 0
    {
        return Err(io::Error::last_os_error());
    }
    let mut actual = 0u32;
    let mut len = size;
    // SAFETY: both output pointers stay valid until getsockopt returns.
    if unsafe {
        libc::getsockopt(
            fd,
            libc::IPPROTO_TCP,
            libc::TCP_NOTSENT_LOWAT,
            (&mut actual as *mut u32).cast(),
            &mut len,
        )
    } != 0
    {
        return Err(io::Error::last_os_error());
    }
    if len != size || actual != requested {
        return Err(io::Error::other(format!(
            "requested {requested}, got {actual} ({len} bytes)"
        )));
    }
    Ok(())
}

/// One bounded queue *below* TLS, never shared between connections. The
/// disabled path forwards vectored I/O too and allocates no record storage.
pub(super) struct RecordWriter<T> {
    pub(super) inner: T,
    bytes: Vec<u8>,
    sent: usize,
    limit: usize,
}

impl<T: Write + Unpin> RecordWriter<T> {
    pub(super) fn new(inner: T, capacity: Option<usize>) -> Self {
        let limit = capacity.unwrap_or_default();
        Self {
            inner,
            bytes: Vec::with_capacity(limit),
            sent: 0,
            limit,
        }
    }

    /// After Pending, continue from the first byte not yet accepted by TCP.
    fn drain(&mut self, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        while self.sent < self.bytes.len() {
            let n = ready!(Pin::new(&mut self.inner).poll_write(cx, &self.bytes[self.sent..]))?;
            if n == 0 {
                return Poll::Ready(Err(io::ErrorKind::WriteZero.into()));
            }
            self.sent += n;
        }
        self.bytes.clear();
        self.sent = 0;
        Poll::Ready(Ok(()))
    }
}

impl<T: Connection> Connection for RecordWriter<T> {
    fn connected(&self) -> Connected {
        self.inner.connected()
    }
}

impl<T: Read + Write + Unpin> Read for RecordWriter<T> {
    fn poll_read(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: ReadBufCursor<'_>,
    ) -> Poll<io::Result<()>> {
        let this = self.get_mut();
        // TLS may switch directions during the handshake. A blocked partial
        // write must still allow a read of an early server response.
        if !this.bytes.is_empty() {
            if let Poll::Ready(Err(e)) = this.drain(cx) {
                return Poll::Ready(Err(e));
            }
        }
        Pin::new(&mut this.inner).poll_read(cx, buf)
    }
}

impl<T: Write + Unpin> Write for RecordWriter<T> {
    fn poll_write(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &[u8],
    ) -> Poll<io::Result<usize>> {
        let this = self.get_mut();
        if this.limit == 0 {
            return Pin::new(&mut this.inner).poll_write(cx, buf);
        }
        if this.sent != 0 || buf.len() > this.limit - this.bytes.len() {
            ready!(this.drain(cx))?;
        }
        // Send standalone control messages immediately. Never split or
        // reorder an earlier queued record to accommodate a later one.
        if buf.len() >= this.limit || (this.bytes.is_empty() && buf.len() < 4096) {
            return Pin::new(&mut this.inner).poll_write(cx, buf);
        }
        this.bytes.extend_from_slice(buf);
        Poll::Ready(Ok(buf.len()))
    }

    fn is_write_vectored(&self) -> bool {
        self.limit == 0 && self.inner.is_write_vectored()
    }

    fn poll_write_vectored(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        bufs: &[io::IoSlice<'_>],
    ) -> Poll<io::Result<usize>> {
        if self.limit == 0 {
            return Pin::new(&mut self.get_mut().inner).poll_write_vectored(cx, bufs);
        }
        match bufs.iter().find(|b| !b.is_empty()) {
            Some(data) => self.poll_write(cx, data),
            None => Poll::Ready(Ok(0)),
        }
    }

    fn poll_flush(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        let this = self.get_mut();
        ready!(this.drain(cx))?;
        Pin::new(&mut this.inner).poll_flush(cx)
    }

    fn poll_shutdown(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        let this = self.get_mut();
        ready!(this.drain(cx))?;
        Pin::new(&mut this.inner).poll_shutdown(cx)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use hyper_util::rt::TokioIo;
    use std::time::Duration;
    use tokio::io::{AsyncReadExt, AsyncWriteExt};

    #[tokio::test]
    async fn new_body_can_start_after_last_piece_and_after_cancellation() {
        let gate = SendWindow::new(Some(1));
        let data = || vec![Bytes::from_static(b"abc"), Bytes::from_static(b"de")];
        let mut first = gate.acquire(data()).await.unwrap();
        assert_eq!(first.next().unwrap().unwrap(), "abc");
        let queued = gate.acquire(data());
        tokio::pin!(queued);
        tokio::select! {
            biased;
            _ = &mut queued => panic!("two bodies streaming"),
            _ = std::future::ready(()) => (),
        }
        assert_eq!(first.next().unwrap().unwrap(), "de");
        let mut second = tokio::time::timeout(Duration::from_secs(1), queued)
            .await
            .unwrap()
            .unwrap();
        assert_eq!(second.next().unwrap().unwrap(), "abc");
        drop(second);
        assert!(
            tokio::time::timeout(Duration::from_secs(1), gate.acquire(data()))
                .await
                .unwrap()
                .is_ok()
        );
    }

    #[tokio::test]
    async fn short_writes_switch_direction_and_shutdown_preserve_bytes() {
        for capacity in [None, Some(133120)] {
            let (raw, mut peer) = tokio::io::duplex(2039);
            let mut client = TokioIo::new(RecordWriter::new(TokioIo::new(raw), capacity));
            let msg: Vec<u8> = (0..180_123).map(|n| (n % 251) as u8).collect();
            let expected = msg.clone();
            let server = tokio::spawn(async move {
                let mut got = vec![0; expected.len()];
                peer.read_exact(&mut got).await.unwrap();
                assert_eq!(got, expected);
                peer.write_all(b"ack").await.unwrap();
                got.clear();
                peer.read_to_end(&mut got).await.unwrap();
                assert_eq!(got, expected[..9000]);
            });
            tokio::time::timeout(Duration::from_secs(5), async {
                for fragment in msg.chunks(16406) {
                    client.write_all(fragment).await.unwrap();
                }
                let mut ack = [0; 3];
                client.read_exact(&mut ack).await.unwrap();
                assert_eq!(&ack, b"ack");
                client.write_all(&msg[..9000]).await.unwrap();
                client.shutdown().await.unwrap();
                server.await.unwrap();
            })
            .await
            .unwrap();
        }
    }

    #[tokio::test]
    async fn flush_does_not_hide_a_failed_write() {
        let (raw, peer) = tokio::io::duplex(1024);
        let mut client = TokioIo::new(RecordWriter::new(TokioIo::new(raw), Some(65536)));
        client.write_all(&[1; 8192]).await.unwrap();
        drop(peer);
        assert!(client.flush().await.is_err());
    }
}
