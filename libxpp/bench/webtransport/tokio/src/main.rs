// Copyright 2026 The libx++ Authors. All rights reserved.
// Use of this source code is governed by a MIT license that can be
// found in the LICENSE file.

// Data-path comparison only. wtransport 0.7.2 resets CONNECT and closes QUIC on session
// teardown. The stricter peer.py close check requires a FIN on CONNECT.

use std::env;
use std::error::Error;
use std::ffi::OsStr;
use std::net::Ipv4Addr;
use std::sync::Arc;
use std::time::Duration;

use tokio::runtime::Builder;
use tokio::task::JoinSet;
use tokio::time::timeout;
use wtransport::endpoint::IncomingSession;
use wtransport::error::{ConnectionError, SendDatagramError, StreamReadError, StreamWriteError};
use wtransport::{Connection, Endpoint, Identity, RecvStream, SendStream, ServerConfig};

const USAGE: &str = "usage: xpp-wtransport-echo-server PORT WORKERS CERT KEY [ORIGIN]";
const MAX_SESSIONS: usize = 64;
const MAX_STREAMS: usize = 128;

fn number(value: &OsStr) -> Option<u16> {
    let text = value.to_str()?;
    if !text.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    text.parse().ok()
}

fn main() -> Result<(), Box<dyn Error>> {
    let args: Vec<_> = env::args_os().skip(1).collect();
    let [port, workers, cert, key, rest @ ..] = args.as_slice() else {
        return Err(USAGE.into());
    };
    let port = number(port).ok_or(USAGE)?;
    let workers = number(workers).filter(|&n| n > 0).ok_or(USAGE)?;
    let origin: Arc<str> = match rest {
        [] => "https://localhost",
        [value] if !value.is_empty() => value.to_str().ok_or(USAGE)?,
        _ => return Err(USAGE.into()),
    }
    .into();

    Builder::new_multi_thread()
        .worker_threads(workers.into())
        .enable_all()
        .build()?
        .block_on(async {
            let identity = Identity::load_pemfiles(cert, key).await?;
            serve(port, identity, origin).await
        })
}

async fn serve(port: u16, identity: Identity, origin: Arc<str>) -> Result<(), Box<dyn Error>> {
    let config = ServerConfig::builder()
        .with_bind_address((Ipv4Addr::LOCALHOST, port).into())
        .with_identity(identity)
        .build();
    let endpoint = Endpoint::server(config)?;
    println!("listening on {}", endpoint.local_addr()?);

    let mut sessions = JoinSet::new();
    loop {
        tokio::select! {
            incoming = endpoint.accept() => {
                if sessions.len() == MAX_SESSIONS {
                    incoming.refuse();
                } else {
                    sessions.spawn(session(incoming, origin.clone()));
                }
            }
            Some(result) = sessions.join_next() => {
                match result {
                    Ok(Ok(()) | Err(ConnectionError::ApplicationClosed(_))) => (),
                    Ok(Err(e)) => eprintln!("session: {e}"),
                    Err(e) => eprintln!("session task: {e}"),
                }
            }
        }
    }
}

async fn session(incoming: IncomingSession, origin: Arc<str>) -> Result<(), ConnectionError> {
    let Ok(request) = timeout(Duration::from_secs(10), incoming).await else {
        return Ok(());
    };
    let request = request?;
    if request.path() != "/echo" {
        request.not_found().await;
        return Ok(());
    }
    let draft = request.headers().get("sec-webtransport-http3-draft02");
    if request.origin() != Some(&origin) || draft.map(String::as_str) != Some("1") {
        request.forbidden().await;
        return Ok(());
    }
    // wtransport advertises the draft-02 settings but leaves the response header to us.
    let connection = request
        .accept_with_headers([("sec-webtransport-http3-draft", "draft02")])
        .await?;
    // Dropping this set on disconnect cancels even a uni reply waiting for stream credit.
    let mut streams = JoinSet::new();
    loop {
        tokio::select! {
            pair = connection.accept_bi(), if streams.len() < MAX_STREAMS => {
                let (send, recv) = pair?;
                streams.spawn(echo(send, recv));
            }
            recv = connection.accept_uni(), if streams.len() < MAX_STREAMS => {
                streams.spawn(reply(connection.clone(), recv?));
            }
            datagram = connection.receive_datagram() => {
                match connection.send_datagram(&*datagram?) {
                    Ok(()) | Err(SendDatagramError::TooLarge) => (),
                    Err(e) => {
                        eprintln!("datagram: {e}");
                        return Ok(());
                    }
                }
            }
            Some(result) = streams.join_next() => {
                if let Err(e) = result {
                    eprintln!("stream task: {e}");
                }
            }
        }
    }
}

async fn reply(connection: Connection, recv: RecvStream) {
    if let Ok(opening) = connection.open_uni().await {
        if let Ok(send) = opening.await {
            echo(send, recv).await;
        }
    }
}

async fn echo(mut send: SendStream, mut recv: RecvStream) {
    let mut buf = vec![0; 16 * 1024];
    loop {
        // A peer can stop reading while it keeps its send half open.
        let write = tokio::select! {
            result = recv.read(&mut buf) => match result {
                Ok(Some(n)) => send.write_all(&buf[..n]).await,
                Ok(None) => {
                    let _ = send.finish().await;
                    return;
                }
                Err(StreamReadError::Reset(code)) => {
                    let _ = send.reset(code);
                    return;
                }
                Err(_) => return,
            },
            stopped = send.stopped() => Err(stopped),
        };
        if let Err(err) = write {
            if let StreamWriteError::Stopped(code) = err {
                recv.stop(code);
            }
            return;
        }
    }
}
