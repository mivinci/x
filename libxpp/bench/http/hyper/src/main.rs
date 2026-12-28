// Copyright 2026 The libx++ Authors. All rights reserved.
// Use of this source code is governed by a MIT license that can be
// found in the LICENSE file.

use std::convert::Infallible;
use std::env;
use std::io;
use std::net::SocketAddr;
use std::sync::Arc;

use bytes::Bytes;
use http::header::{HeaderName, HeaderValue, HOST};
use http::{Request, Response, StatusCode, Uri, Version};
use http_body_util::{BodyExt, Either, Full};
use hyper::body::Incoming;
use hyper::server::conn::http1;
use hyper::service::service_fn;
use hyper_util::client::legacy::connect::HttpConnector;
use hyper_util::client::legacy::Client;
use hyper_util::rt::{TokioExecutor, TokioIo};
use hyper_util::server::conn::auto;
use rustls::pki_types::pem::PemObject;
use rustls::pki_types::{CertificateDer, PrivateKeyDer};
use rustls::ServerConfig;
use tokio::net::{TcpListener, TcpStream};
use tokio::signal;
use tokio_rustls::TlsAcceptor;

const COMPUTE_ROUNDS: usize = 131_072;
const LCG_MULTIPLIER: u64 = 6_364_136_223_846_793_005;
const LCG_INCREMENT: u64 = 1_442_695_040_888_963_407;

type ProxyClient = Client<HttpConnector, Incoming>;
type ProxyResponse = Response<Either<Incoming, Full<Bytes>>>;

struct Proxy {
    client: ProxyClient,
    upstream: Uri,
    host: HeaderValue,
}

type SharedProxy = Arc<Proxy>;

struct Config {
    port: u16,
    workers: Option<usize>,
    tls: Option<(String, String)>,
}

fn usage(program: &str) -> ! {
    eprintln!(
        "Usage: {program} [port [workers [cert.pem key.pem]]]\n\
     port: 0-65535 (default 8080, 0 selects a free port)\n\
     workers: positive integer (default: Tokio runtime worker count)\n\
     Supply a PEM certificate and matching private key to enable HTTPS."
    );
    std::process::exit(1);
}

fn parse_u16(text: &str) -> Option<u16> {
    if text.is_empty() || !text.bytes().all(|byte| byte.is_ascii_digit()) {
        return None;
    }
    text.parse().ok()
}

fn parse_workers(text: &str) -> Option<usize> {
    if text.is_empty() || !text.bytes().all(|byte| byte.is_ascii_digit()) {
        return None;
    }
    match text.parse::<usize>() {
        Ok(value) if value > 0 => Some(value),
        _ => None,
    }
}

fn parameter(uri: &Uri, key: &str) -> Option<u64> {
    let value = uri
        .query()?
        .split('&')
        .find_map(|pair| pair.strip_prefix(key))?;
    if !value.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    value.parse().ok()
}

fn compute_value(uri: &Uri) -> String {
    let mut value = parameter(uri, "seed=").unwrap_or(1);
    for _ in 0..COMPUTE_ROUNDS {
        value = value
            .wrapping_mul(LCG_MULTIPLIER)
            .wrapping_add(LCG_INCREMENT);
    }
    value.to_string()
}

fn strip_hop_by_hop(headers: &mut http::HeaderMap) {
    let nominated: Vec<_> = headers
        .get_all("connection")
        .iter()
        .flat_map(|value| value.as_bytes().split(|&b| b == b','))
        .filter_map(|token| HeaderName::from_bytes(token.trim_ascii()).ok())
        .collect();
    for name in nominated {
        headers.remove(name);
    }
    for name in [
        "connection",
        "keep-alive",
        "proxy-connection",
        "proxy-authenticate",
        "proxy-authorization",
        "te",
        "trailer",
        "transfer-encoding",
        "upgrade",
        "http2-settings",
    ] {
        headers.remove(name);
    }
}

fn reply(status: StatusCode, bytes: Bytes) -> ProxyResponse {
    let mut response = Response::new(Either::Right(Full::new(bytes)));
    *response.status_mut() = status;
    response
}

async fn proxy_request(proxy: &Proxy, req: Request<Incoming>) -> ProxyResponse {
    let (mut parts, body) = req.into_parts();
    strip_hop_by_hop(&mut parts.headers);
    parts.headers.insert(HOST, proxy.host.clone());
    let mut uri = proxy.upstream.clone().into_parts();
    uri.path_and_query = parts.uri.path_and_query().cloned();
    parts.uri = Uri::from_parts(uri).expect("validated upstream and path");
    parts.version = Version::HTTP_11;
    let outbound = Request::from_parts(parts, body);
    match proxy.client.request(outbound).await {
        Ok(mut response) => {
            strip_hop_by_hop(response.headers_mut());
            response.map(Either::Left)
        }
        Err(_) => reply(StatusCode::BAD_GATEWAY, Bytes::new()),
    }
}

async fn handle(req: Request<Incoming>, proxy: Option<SharedProxy>) -> ProxyResponse {
    if let Some(proxy) = proxy {
        return proxy_request(&proxy, req).await;
    }
    let bytes = match (req.method().as_str(), req.uri().path()) {
        ("GET", "/ping") => Bytes::from_static(b"pong"),
        ("GET", "/echo") => {
            let size = parameter(req.uri(), "size=")
                .filter(|&n| n != 0)
                .unwrap_or(64)
                .min(1048576);
            Bytes::from(vec![b'x'; size as usize])
        }
        ("GET", "/compute") => Bytes::from(compute_value(req.uri())),
        ("POST", "/echo") => match req.into_body().collect().await {
            Ok(body) => body.to_bytes(),
            Err(_) => return reply(StatusCode::BAD_REQUEST, Bytes::new()),
        },
        _ => return reply(StatusCode::NOT_FOUND, Bytes::new()),
    };
    reply(StatusCode::OK, bytes)
}

fn upstream_from_env() -> io::Result<Option<Uri>> {
    let Some(raw) = env::var("XPP_BENCH_UPSTREAM").ok() else {
        return Ok(None);
    };
    let uri: Uri = raw
        .parse()
        .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "invalid XPP_BENCH_UPSTREAM"))?;
    if uri.scheme_str() != Some("http") || uri.authority().is_none() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "XPP_BENCH_UPSTREAM must be an http:// URI",
        ));
    }
    Ok(Some(uri))
}

fn build_proxy(upstream: Uri) -> SharedProxy {
    let mut connector = HttpConnector::new();
    connector.enforce_http(true);
    connector.set_nodelay(true);
    let mut builder = Client::builder(TokioExecutor::new());
    builder
        .pool_max_idle_per_host(256)
        .retry_canceled_requests(false)
        .set_host(false);
    Arc::new(Proxy {
        host: HeaderValue::from_str(upstream.authority().unwrap().as_str()).unwrap(),
        client: builder.build(connector),
        upstream,
    })
}

fn load_tls(cert_path: &str, key_path: &str) -> io::Result<TlsAcceptor> {
    let certs = CertificateDer::pem_file_iter(cert_path)
        .map_err(io::Error::other)?
        .collect::<Result<Vec<_>, _>>()
        .map_err(io::Error::other)?;
    let key = PrivateKeyDer::from_pem_file(key_path).map_err(io::Error::other)?;
    let mut config =
        ServerConfig::builder_with_provider(Arc::new(rustls::crypto::ring::default_provider()))
            .with_safe_default_protocol_versions()
            .map_err(io::Error::other)?
            .with_no_client_auth()
            .with_single_cert(certs, key)
            .map_err(io::Error::other)?;
    config.alpn_protocols = vec![b"h2".to_vec(), b"http/1.1".to_vec()];
    Ok(TlsAcceptor::from(Arc::new(config)))
}

async fn serve_connection(
    stream: TcpStream,
    tls: Option<TlsAcceptor>,
    proxy: Option<SharedProxy>,
    shutdown: hyper_util::server::graceful::Watcher,
) {
    if let Some(acceptor) = tls {
        let Ok(tls_stream) = acceptor.accept(stream).await else {
            return;
        };
        let h2 = tls_stream
            .get_ref()
            .1
            .alpn_protocol()
            .map(|protocol| protocol == b"h2")
            .unwrap_or(false);
        let io = TokioIo::new(tls_stream);
        let service = service_fn(move |req| {
            let proxy = proxy.clone();
            async move { Ok::<_, Infallible>(handle(req, proxy).await) }
        });
        let connection = {
            let builder = auto::Builder::new(TokioExecutor::new());
            let builder = if h2 {
                builder.http2_only()
            } else {
                builder.http1_only()
            };
            builder.serve_connection(io, service).into_owned()
        };
        let _ = shutdown.watch(connection).await;
    } else {
        let io = TokioIo::new(stream);
        let service = service_fn(move |req| {
            let proxy = proxy.clone();
            async move { Ok::<_, Infallible>(handle(req, proxy).await) }
        });
        let connection = http1::Builder::new().serve_connection(io, service);
        let _ = shutdown.watch(connection).await;
    }
}

fn parse_args(args: &[String]) -> Config {
    if args.len() != 1 && args.len() != 2 && args.len() != 3 && args.len() != 5 {
        usage(&args[0]);
    }
    let port = match args.get(1) {
        Some(value) => parse_u16(value).unwrap_or_else(|| usage(&args[0])),
        None => 8080,
    };
    let workers = match args.get(2) {
        Some(value) => parse_workers(value).unwrap_or_else(|| usage(&args[0])),
        None => 0,
    };
    if args.len() == 5 && (args[3].is_empty() || args[4].is_empty()) {
        usage(&args[0]);
    }
    Config {
        port,
        workers: (workers > 0).then_some(workers),
        tls: (args.len() == 5).then(|| (args[3].clone(), args[4].clone())),
    }
}

async fn run(config: Config) -> io::Result<()> {
    let listener = TcpListener::bind(SocketAddr::from(([0, 0, 0, 0], config.port))).await?;
    let local_port = listener.local_addr()?.port();
    let tls = match config.tls {
        Some((cert, key)) => Some(load_tls(&cert, &key)?),
        None => None,
    };
    let proxy = upstream_from_env()?.map(build_proxy);

    println!("Hyper echo server listening on 0.0.0.0:{local_port}");
    println!("  GET  /ping        → 200 \"pong\"");
    println!("  GET  /echo?size=N → 200 with N bytes");
    println!("  POST /echo        → 200 echo body");
    println!("  GET  /compute     → 200 decimal value");
    if proxy.is_some() {
        println!("  upstream proxy enabled");
    }
    {
        use std::io::Write;
        std::io::stdout().flush()?;
    }

    let shutdown = wait_for_shutdown();
    tokio::pin!(shutdown);
    let graceful = hyper_util::server::graceful::GracefulShutdown::new();

    let mut connections = tokio::task::JoinSet::new();
    loop {
        tokio::select! {
          _ = &mut shutdown => break,
          accepted = listener.accept() => {
            let (stream, _) = accepted?;
            stream.set_nodelay(true)?;
            let tls = tls.clone();
            let proxy = proxy.clone();
            let watcher = graceful.watcher();
            connections.spawn(async move {
              serve_connection(stream, tls, proxy, watcher).await;
            });
          }
          Some(result) = connections.join_next(), if !connections.is_empty() => {
            if let Err(error) = result {
              eprintln!("connection task failed: {error}");
            }
          }
        }
    }
    drop(listener);
    // Include pending TLS handshakes in the grace period.
    if tokio::time::timeout(std::time::Duration::from_secs(5), graceful.shutdown())
        .await
        .is_err()
    {
        connections.abort_all();
    }
    while connections.join_next().await.is_some() {}
    Ok(())
}

async fn wait_for_shutdown() {
    #[cfg(unix)]
    {
        let mut term =
            signal::unix::signal(signal::unix::SignalKind::terminate()).expect("register SIGTERM");
        tokio::select! {
          _ = signal::ctrl_c() => {}
          _ = term.recv() => {}
        }
    }
    #[cfg(not(unix))]
    {
        let _ = signal::ctrl_c().await;
    }
}

fn main() {
    let args: Vec<String> = env::args().collect();
    let config = parse_args(&args);
    let mut builder = tokio::runtime::Builder::new_multi_thread();
    if let Some(workers) = config.workers {
        builder.worker_threads(workers);
    }
    let runtime = builder.enable_all().build().expect("build Tokio runtime");
    if let Err(error) = runtime
        .block_on(runtime.spawn(run(config)))
        .expect("server task")
    {
        eprintln!("Hyper echo server failed: {error}");
        std::process::exit(1);
    }
}
