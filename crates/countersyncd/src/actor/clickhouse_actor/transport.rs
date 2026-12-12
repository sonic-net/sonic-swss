//! HTTP/1 connection pool private to the sink. Only newly connected ClickHouse
//! TCP sockets may be tuned; never change a namespace sysctl or a Netlink fd.
use super::{read_limited, Config, InsertError, MAX_CONFIG_BYTES};
use crate::actor::netlink_utils::{get_int_sockopt, set_int_sockopt};
use base64::{engine::general_purpose::STANDARD, Engine as _};
use hyper::{
    header::{AUTHORIZATION, CONTENT_LENGTH, CONTENT_TYPE},
    Request, Uri,
};
use hyper_tls::HttpsConnector;
use hyper_util::{
    client::legacy::{
        connect::{
            dns::{GaiResolver, Name},
            HttpConnector,
        },
        Client,
    },
    rt::{TokioExecutor, TokioIo, TokioTimer},
};
use reqwest::{Body, Url};
use std::{
    error::Error,
    fmt,
    future::Future,
    io,
    net::SocketAddr,
    os::fd::AsRawFd,
    pin::Pin,
    task::{Context, Poll},
    time::Duration,
};
use tokio::{net::TcpStream, time::timeout};
use tower_service::Service;

type BoxError = Box<dyn Error + Send + Sync>;
type Connecting<T> = Pin<Box<dyn Future<Output = Result<T, BoxError>> + Send>>;
pub(super) const MAX_SEND_BUFFER_BYTES: usize = 256 * super::MIB;

#[derive(Debug)]
struct SendBufferError(String);
impl fmt::Display for SendBufferError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.0)
    }
}
impl Error for SendBufferError {}

fn request_error(e: hyper_util::client::legacy::Error) -> InsertError {
    let mut cause = e.source();
    while let Some(err) = cause {
        if let Some(setting) = err.downcast_ref::<SendBufferError>() {
            return InsertError::Fatal(setting.to_string());
        }
        if err
            .downcast_ref::<io::Error>()
            .is_some_and(|e| e.kind() == io::ErrorKind::TimedOut)
        {
            return InsertError::Unavailable(
                "ClickHouse timeout establishing the TCP/TLS connection".into(),
            );
        }
        cause = err.source();
    }
    InsertError::Unavailable(format!(
        "ClickHouse {}: {e}",
        if e.is_connect() {
            "connection"
        } else {
            "transport"
        }
    ))
}

/// A configured value denotes the *effective* Linux SO_SNDBUF (ss -m `tb`).
/// Linux doubles the setsockopt argument. Avoid requiring a capability when
/// the normal option already grants the requested amount.
fn set_send_buffer(stream: &TcpStream, bytes: usize) -> Result<(), SendBufferError> {
    debug_assert!((4096..=MAX_SEND_BUFFER_BYTES).contains(&bytes));
    let request = bytes.div_ceil(2) as libc::c_int;
    let fd = stream.as_raw_fd();
    let read = || {
        get_int_sockopt(fd, libc::SO_SNDBUF)
            .map_err(|e| SendBufferError(format!("ClickHouse getsockopt(SO_SNDBUF): {e}")))
    };
    set_int_sockopt(fd, libc::SO_SNDBUF, request)
        .map_err(|e| SendBufferError(format!("ClickHouse setsockopt(SO_SNDBUF): {e}")))?;
    let mut granted = read()?;
    let mut method = "SO_SNDBUF";
    if granted < bytes {
        set_int_sockopt(fd, libc::SO_SNDBUFFORCE, request).map_err(|e| SendBufferError(format!(
            "ClickHouse tcp_send_buffer_bytes={bytes}: SO_SNDBUF granted {granted}; SO_SNDBUFFORCE requires effective CAP_NET_ADMIN: {e}"
        )))?;
        method = "SO_SNDBUFFORCE";
        granted = read()?;
    }
    if granted < bytes {
        return Err(SendBufferError(format!(
            "ClickHouse tcp_send_buffer_bytes={bytes}: {method} granted only {granted}"
        )));
    }
    log::debug!("ClickHouse TCP send buffer: requested={bytes} granted={granted} method={method}");
    Ok(())
}

#[derive(Clone)]
struct EndpointResolver(Option<SocketAddr>);
impl Service<Name> for EndpointResolver {
    type Response = std::vec::IntoIter<SocketAddr>;
    type Error = io::Error;
    type Future = Pin<Box<dyn Future<Output = io::Result<Self::Response>> + Send>>;

    fn poll_ready(&mut self, _: &mut Context<'_>) -> Poll<io::Result<()>> {
        Poll::Ready(Ok(()))
    }
    fn call(&mut self, name: Name) -> Self::Future {
        // HttpConnector retains the IPv6 scope ID and applies the endpoint
        // port (if explicit). TLS still uses the hostname from the original URI.
        if let Some(addr) = self.0 {
            return Box::pin(std::future::ready(Ok(vec![addr].into_iter())));
        }
        let resolving = GaiResolver::new().call(name);
        Box::pin(async move { Ok(resolving.await?.collect::<Vec<_>>().into_iter()) })
    }
}

#[derive(Clone)]
struct ClickHouseTcp {
    http: HttpConnector<EndpointResolver>,
    send_buffer: Option<usize>,
}
impl Service<Uri> for ClickHouseTcp {
    type Response = TokioIo<TcpStream>;
    type Error = BoxError;
    type Future = Connecting<Self::Response>;

    fn poll_ready(&mut self, cx: &mut Context<'_>) -> Poll<Result<(), BoxError>> {
        self.http.poll_ready(cx).map_err(Into::into)
    }

    fn call(&mut self, uri: Uri) -> Self::Future {
        let send_buffer = self.send_buffer;
        let connecting = self.http.call(uri);
        Box::pin(async move {
            let stream = connecting.await?;
            if let Some(bytes) = send_buffer {
                set_send_buffer(stream.inner(), bytes)?;
            }
            Ok(stream)
        })
    }
}

#[derive(Clone)]
struct TimedConnect {
    https: HttpsConnector<ClickHouseTcp>,
    limit: Duration,
}
impl Service<Uri> for TimedConnect {
    type Response = <HttpsConnector<ClickHouseTcp> as Service<Uri>>::Response;
    type Error = BoxError;
    type Future = Connecting<Self::Response>;

    fn poll_ready(&mut self, cx: &mut Context<'_>) -> Poll<Result<(), BoxError>> {
        self.https.poll_ready(cx)
    }
    fn call(&mut self, uri: Uri) -> Self::Future {
        let connecting = self.https.call(uri);
        let limit = self.limit;
        Box::pin(async move {
            timeout(limit, connecting).await.map_err(|_| {
                io::Error::new(
                    io::ErrorKind::TimedOut,
                    "ClickHouse TCP/TLS connect timeout",
                )
            })?
        })
    }
}

#[derive(Clone)]
pub(super) struct HttpClient {
    inner: Client<TimedConnect, Body>,
    pub(super) request_timeout: Duration,
}
impl HttpClient {
    pub(super) fn new(cfg: &Config) -> Result<Self, String> {
        let mut tls = native_tls::TlsConnector::builder();
        if let Some(path) = &cfg.ca_file {
            let pem = read_limited(path, MAX_CONFIG_BYTES)?;
            tls.add_root_certificate(
                native_tls::Certificate::from_pem(&pem).map_err(|e| e.to_string())?,
            );
        }
        let mut http = HttpConnector::new_with_resolver(EndpointResolver(cfg.connect_addr));
        http.enforce_http(false); // TLS is provided by HttpsConnector
        http.set_connect_timeout(Some(Duration::from_secs(cfg.connect_timeout_seconds)));
        http.set_nodelay(true);
        // Preserve the pinned reqwest transport's TCP defaults; only an explicit
        // tcp_send_buffer_bytes changes the kernel's send-buffer policy.
        http.set_keepalive(Some(Duration::from_secs(15)));
        http.set_keepalive_interval(Some(Duration::from_secs(15)));
        http.set_keepalive_retries(Some(3));
        http.set_tcp_user_timeout(Some(Duration::from_secs(30)));
        let tcp = ClickHouseTcp {
            http,
            send_buffer: cfg.tcp_send_buffer_bytes,
        };
        let mut https = HttpsConnector::from((tcp, tls.build().map_err(|e| e.to_string())?.into()));
        https.https_only(!cfg!(test)); // production Config also rejects all non-HTTPS endpoints
                                       // The socket connect timeout alone does not include DNS and TLS.
        let connector = TimedConnect {
            https,
            limit: Duration::from_secs(cfg.connect_timeout_seconds),
        };
        let inner = Client::builder(TokioExecutor::new())
            .pool_timer(TokioTimer::new())
            .pool_idle_timeout(Duration::from_secs(15))
            .pool_max_idle_per_host(cfg.in_flight)
            .retry_canceled_requests(false)
            .build(connector);
        Ok(Self {
            inner,
            request_timeout: Duration::from_secs(cfg.request_timeout_seconds),
        })
    }

    pub(super) async fn post(
        &self,
        url: &Url,
        auth: &hyper::header::HeaderValue,
        body: Body,
        size: usize,
    ) -> Result<reqwest::Response, InsertError> {
        let req = Request::post(url.as_str())
            .header(AUTHORIZATION, auth.clone())
            .header(CONTENT_TYPE, "application/octet-stream")
            .header(CONTENT_LENGTH, size)
            .body(body)
            .map_err(|e| InsertError::Fatal(format!("ClickHouse request: {e}")))?;
        let res = self.inner.request(req).await.map_err(request_error)?;
        Ok(reqwest::Response::from(res.map(Body::wrap)))
    }
}

pub(super) fn basic_auth(user: &str, password: &str) -> hyper::header::HeaderValue {
    let encoded = STANDARD.encode(format!("{user}:{password}"));
    let mut value = hyper::header::HeaderValue::from_str(&format!("Basic {encoded}"))
        .expect("base64 is a valid HTTP header");
    value.set_sensitive(true);
    value
}

#[cfg(test)]
mod tests {
    use super::*;
    use tokio::{
        io::{AsyncReadExt, AsyncWriteExt},
        net::TcpListener,
    };

    fn config() -> Config {
        serde_yaml::from_str("endpoint: https://clickhouse.invalid\ndatabase: db\ntable: t\nsource: device\nuser: test\npassword_file: unused\ncpus: [0]").unwrap()
    }

    #[tokio::test]
    async fn applies_effective_size_to_new_connections_without_changing_other_sockets() {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let reference = TcpStream::connect(addr).await.unwrap();
        let previous = get_int_sockopt(reference.as_raw_fd(), libc::SO_SNDBUF).unwrap();
        let mut connector = ClickHouseTcp {
            http: HttpConnector::new_with_resolver(EndpointResolver(Some(addr))),
            send_buffer: Some(65535),
        };
        let uri: Uri = format!("http://clickhouse.invalid:{}/", addr.port())
            .parse()
            .unwrap();
        for _ in 0..2 {
            let socket = connector.call(uri.clone()).await.unwrap();
            assert_eq!(
                get_int_sockopt(socket.inner().as_raw_fd(), libc::SO_SNDBUF).unwrap(),
                65536
            );
        }
        assert_eq!(
            get_int_sockopt(reference.as_raw_fd(), libc::SO_SNDBUF).unwrap(),
            previous
        );
        assert!(config().tcp_send_buffer_bytes.is_none());
        for invalid in [0, 4095, MAX_SEND_BUFFER_BYTES + 1] {
            let mut cfg = config();
            cfg.tcp_send_buffer_bytes = Some(invalid);
            assert!(cfg
                .validate()
                .unwrap_err()
                .contains("tcp_send_buffer_bytes"));
        }
    }

    #[tokio::test]
    async fn high_buffer_is_verified_or_reported_as_a_fatal_local_setting() {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let mut cfg = config();
        cfg.connect_addr = Some(addr);
        cfg.tcp_send_buffer_bytes = Some(128 * super::super::MIB);
        let tcp = TcpStream::connect(addr).await.unwrap();
        let (first, _) = listener.accept().await.unwrap();
        drop(first);
        let actual = set_send_buffer(&tcp, cfg.tcp_send_buffer_bytes.unwrap());
        if actual.is_ok() {
            assert_eq!(
                get_int_sockopt(tcp.as_raw_fd(), libc::SO_SNDBUF).unwrap(),
                128 * super::super::MIB
            );
        } else {
            let client = HttpClient::new(&cfg).unwrap();
            let url = Url::parse(&format!("http://clickhouse.invalid:{}/", addr.port())).unwrap();
            let response = client
                .post(&url, &basic_auth("u", "p"), Body::default(), 0)
                .await;
            assert!(
                matches!(response, Err(InsertError::Fatal(message)) if message.contains("SO_SNDBUFFORCE") && message.contains("CAP_NET_ADMIN"))
            );
        }
    }

    #[tokio::test]
    async fn tuned_pool_preserves_the_request_and_endpoint_hostname() {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let peer = tokio::spawn(async move {
            for _ in 0..2 {
                let (mut tcp, _) = listener.accept().await.unwrap();
                let mut head = Vec::new();
                while !head.ends_with(b"\r\n\r\n") {
                    head.push(tcp.read_u8().await.unwrap());
                    assert!(head.len() < 8192);
                }
                let headers = String::from_utf8(head).unwrap();
                let auth = headers
                    .lines()
                    .filter_map(|line| line.split_once(':'))
                    .find(|(name, _)| name.eq_ignore_ascii_case("authorization"))
                    .unwrap()
                    .1
                    .trim();
                assert_eq!(auth, "Basic dTpw");
                let text = headers.to_ascii_lowercase();
                assert!(text.starts_with("post /?query=insert http/1.1\r\n"));
                assert!(text.contains(&format!("host: clickhouse.invalid:{}\r\n", addr.port())));
                let mut payload = [0; 3];
                tcp.read_exact(&mut payload).await.unwrap();
                assert_eq!(&payload, b"abc");
                tcp.write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
                    .await
                    .unwrap();
            }
        });
        let mut cfg = config();
        cfg.connect_addr = Some(addr);
        cfg.tcp_send_buffer_bytes = Some(65536);
        let url = Url::parse(&format!(
            "http://clickhouse.invalid:{}/?query=insert",
            addr.port()
        ))
        .unwrap();
        for _ in 0..2 {
            let client = HttpClient::new(&cfg).unwrap();
            let mut res = client
                .post(&url, &basic_auth("u", "p"), Body::from("abc"), 3)
                .await
                .unwrap();
            assert_eq!(res.status(), hyper::StatusCode::OK);
            assert!(res.chunk().await.unwrap().is_none());
        }
        peer.await.unwrap();
    }
}
