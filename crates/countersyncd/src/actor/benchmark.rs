//! Input for `benches/ipfix_sender.cpp`: a local Netlink socket in place of the kernel's
//! multicast group. Everything behind the socket runs as usual.
use std::num::NonZeroU32;
#[cfg(not(test))]
use {
    super::netlink_utils::set_socket_rcvbuf,
    netlink_sys::{protocols::NETLINK_USERSOCK, Socket, SocketAddr},
    std::io,
};

#[derive(clap::Args)]
pub struct BenchmarkArgs {
    /// Receive data from this NETLINK_USERSOCK port ID instead of the kernel
    #[arg(long, value_name = "PORT_ID")]
    benchmark_usersock: Option<NonZeroU32>,
}

#[cfg(not(test))]
impl BenchmarkArgs {
    pub fn open(&self, rcvbuf: usize) -> io::Result<Option<Socket>> {
        let Some(peer) = self.benchmark_usersock else {
            return Ok(None);
        };
        let mut socket = Socket::new(NETLINK_USERSOCK)?;
        let local = socket.bind_auto()?.port_number();
        socket.connect(&SocketAddr::new(peer.get(), 0))?;
        socket.set_non_blocking(true)?;
        set_socket_rcvbuf(&socket, rcvbuf);
        log::info!(
            "Benchmark NETLINK_USERSOCK listening port_id={local} peer={peer} rcvbuf={}",
            socket.get_rx_buf_sz()?
        );
        Ok(Some(socket))
    }
}
