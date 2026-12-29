// Copyright 2026 The libx++ Authors. All rights reserved.
// Use of this source code is governed by a MIT license that can be
// found in the LICENSE file.

use std::env;
use std::future::pending;
use std::net::SocketAddr;
use std::num::NonZeroUsize;

use http_body_util::BodyExt;
use tokio::runtime::Builder;
use tokio_stream::StreamExt;
use tonic::body::Body;
use tonic::metadata::MetadataMap;
use tonic::transport::server::TcpIncoming;
use tonic::transport::Server;
use tonic::{Request, Response, Status, Streaming};
use tower::util::MapResponseLayer;

mod echo {
    tonic::include_proto!("echo");
}

use echo::echo_server::{Echo, EchoServer};
use echo::Packet;

const WAIT_FOR_CANCEL: u32 = u32::MAX - 1;
const ECHO_TRAILERS: u32 = u32::MAX - 2;

type PacketResult = Result<Packet, Status>;

struct EchoService;

fn check_packet(packet: Packet) -> PacketResult {
    if packet.seq == u32::MAX {
        return Err(Status::invalid_argument("bad packet"));
    }
    Ok(packet)
}

// Tonic sends response metadata as initial headers. Add the requested tokens to
// its final grpc-status frame, preserving the wire encoding of binary metadata.
fn echo_trailers(mut response: http::Response<Body>) -> http::Response<Body> {
    let Some(metadata) = response.extensions_mut().remove::<MetadataMap>() else {
        return response;
    };
    let headers = metadata.into_headers();
    response.map(|body| {
        Body::new(body.map_frame(move |mut frame| {
            if let Some(trailers) = frame.trailers_mut() {
                for key in ["x-token", "x-token-bin"] {
                    for value in headers.get_all(key) {
                        trailers.append(key, value.clone());
                    }
                }
            }
            frame
        }))
    })
}

#[tonic::async_trait]
impl Echo for EchoService {
    async fn unary(&self, request: Request<Packet>) -> Result<Response<Packet>, Status> {
        if request.get_ref().seq == WAIT_FOR_CANCEL {
            // The peer's stream reset drops the pending handler.
            drop(request);
            return pending().await;
        }
        let (metadata, _, packet) = request.into_parts();
        let mut response = Response::new(check_packet(packet)?);
        if response.get_ref().seq == ECHO_TRAILERS {
            response.extensions_mut().insert(metadata);
        }
        Ok(response)
    }

    type ExpandStream = tokio_stream::Iter<std::array::IntoIter<PacketResult, 3>>;

    async fn expand(
        &self,
        request: Request<Packet>,
    ) -> Result<Response<Self::ExpandStream>, Status> {
        let packet = request.into_inner();
        let replies = [0, 1, 2].map(|i| {
            Ok(Packet {
                data: packet.data.clone(),
                seq: packet.seq.wrapping_add(i),
            })
        });
        Ok(Response::new(tokio_stream::iter(replies)))
    }

    async fn collect(
        &self,
        request: Request<Streaming<Packet>>,
    ) -> Result<Response<Packet>, Status> {
        let mut stream = request.into_inner();
        let mut data = Vec::new();
        let mut seq = 0;
        while let Some(packet) = stream.message().await? {
            data.extend_from_slice(&packet.data);
            seq += 1;
        }
        Ok(Response::new(Packet {
            data: data.into(),
            seq,
        }))
    }

    type ChatStream =
        tokio_stream::adapters::Map<Streaming<Packet>, fn(PacketResult) -> PacketResult>;

    async fn chat(
        &self,
        request: Request<Streaming<Packet>>,
    ) -> Result<Response<Self::ChatStream>, Status> {
        let replies: Self::ChatStream =
            request.into_inner().map(|item| item.and_then(check_packet));
        Ok(Response::new(replies))
    }
}

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let args: Vec<_> = env::args().collect();
    let [_, port, workers] = args.as_slice() else {
        return Err("usage: xpp-tonic-echo-server PORT WORKERS".into());
    };
    let addr = SocketAddr::from(([127, 0, 0, 1], port.parse::<u16>()?));
    let runtime = Builder::new_multi_thread()
        .worker_threads(workers.parse::<NonZeroUsize>()?.get())
        .enable_all()
        .build()?;
    let _guard = runtime.enter();
    let incoming = TcpIncoming::bind(addr)?.with_nodelay(Some(true));
    println!("listening on {}", incoming.local_addr()?);
    let server = Server::builder()
        .layer(MapResponseLayer::new(echo_trailers))
        .serve_with_incoming(EchoServer::new(EchoService), incoming);
    // Run the accept loop on a worker so the main thread only waits.
    runtime.block_on(runtime.spawn(server))??;
    Ok(())
}
