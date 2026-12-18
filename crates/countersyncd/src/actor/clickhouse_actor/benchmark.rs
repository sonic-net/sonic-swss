//! Local unicast input for `benches/ipfix_sender.cpp`. Only the socket is
//! injected; SWSS, Netlink framing, IPFIX decoding and fanout run as usual.

#[derive(clap::Args)]
pub struct BenchmarkArgs {
    /// Receive NETLINK_USERSOCK datagrams from this local Netlink port ID.
    #[arg(long, requires = "benchmark_redis_socket", value_name = "PEER_PORT_ID")]
    benchmark_usersock: Option<std::num::NonZeroU32>,
    /// Private Redis socket mounted at /var/run/redis/redis.sock in the test namespace.
    #[arg(long, requires = "benchmark_usersock")]
    benchmark_redis_socket: Option<std::path::PathBuf>,
    /// SONiC database names and separators for the private Redis instance.
    #[arg(long, requires = "benchmark_usersock")]
    benchmark_db_config: Option<String>,
}

#[cfg(not(test))]
pub mod input {
    use super::BenchmarkArgs;
    use crate::actor::netlink_utils;
    use netlink_sys::{protocols::NETLINK_USERSOCK, Socket, SocketAddr};
    use std::os::unix::fs::{FileTypeExt, MetadataExt};
    use std::{fs, io, num::NonZeroU32};

    pub fn usersock(peer: NonZeroU32, bytes: usize) -> io::Result<(Socket, u32)> {
        let mut socket = Socket::new(NETLINK_USERSOCK)?;
        let local = socket.bind_auto()?.port_number();
        if local == 0 || local == peer.get() {
            return Err(io::Error::other("expected distinct unicast port IDs"));
        }
        socket.connect(&SocketAddr::new(peer.get(), 0))?;
        socket.set_non_blocking(true)?;
        netlink_utils::set_socket_rcvbuf(&socket, bytes);
        let granted = socket.get_rx_buf_sz()?;
        log::info!(
            "Benchmark NETLINK_USERSOCK listening port_id={local} peer={peer} rcvbuf={granted}"
        );
        Ok((socket, local))
    }

    impl BenchmarkArgs {
        pub fn open(self, bytes: usize) -> io::Result<Option<Socket>> {
            let Some(peer) = self.benchmark_usersock else {
                return Ok(None);
            };
            // SwssActor opens the standard SONiC path. Verify it sees the same
            // private socket that the sender's templates will be loaded into.
            let expected = fs::metadata(self.benchmark_redis_socket.ok_or_else(|| {
                io::Error::other("benchmark input requires a private --benchmark-redis-socket")
            })?)?;
            let mounted = fs::metadata("/var/run/redis/redis.sock")?;
            if !expected.file_type().is_socket()
                || (expected.dev(), expected.ino()) != (mounted.dev(), mounted.ino())
            {
                return Err(io::Error::other(
                    "mount the private benchmark Redis socket at /var/run/redis/redis.sock",
                ));
            }
            if let Some(path) = self.benchmark_db_config {
                swss_common::sonic_db_config_initialize(&path)
                    .map_err(|e| io::Error::other(e.to_string()))?;
            }
            Ok(Some(usersock(peer, bytes)?.0))
        }
    }
}
