use std::net::Ipv4Addr;

use http_body_util::{BodyExt, Full, Limited};
use hyper::body::{Bytes, Incoming};
use hyper::header::{ALLOW, CONTENT_TYPE};
use hyper::server::conn::http1;
use hyper::service::service_fn;
use hyper::{Method, Request, Response, StatusCode};
use hyper_util::rt::TokioIo;
use serde::Serialize;
use tokio::net::TcpSocket;

#[derive(Serialize)]
struct HelloResponse {
    hello: &'static str,
}

async fn hello(req: Request<Incoming>) -> hyper::http::Result<Response<Full<Bytes>>> {
    if req.uri().path() == "/echo" {
        return echo(req).await;
    }
    let plain_text = "text/plain; charset=utf-8";
    let response = Response::builder();
    if req.uri().path() != "/" {
        return response
            .status(StatusCode::NOT_FOUND)
            .header(CONTENT_TYPE, plain_text)
            .body(Full::new(Bytes::from_static(b"404 page not found\n")));
    }
    if req.method() != Method::GET {
        return response
            .status(StatusCode::METHOD_NOT_ALLOWED)
            .header(ALLOW, "GET")
            .header(CONTENT_TYPE, plain_text)
            .body(Full::new(Bytes::from_static(b"Method Not Allowed\n")));
    }
    let body =
        serde_json::to_vec(&HelloResponse { hello: "world" }).expect("json serialize failed");
    response
        .header(CONTENT_TYPE, "application/json")
        .body(Full::new(Bytes::from(body)))
}

async fn echo(req: Request<Incoming>) -> hyper::http::Result<Response<Full<Bytes>>> {
    let response = Response::builder();
    if req.method() != Method::POST {
        return response
            .status(StatusCode::METHOD_NOT_ALLOWED)
            .header(ALLOW, "POST")
            .header(CONTENT_TYPE, "text/plain; charset=utf-8")
            .body(Full::new(Bytes::from_static(b"Method Not Allowed\n")));
    }
    match Limited::new(req.into_body(), 1 << 20).collect().await {
        Ok(body) => response
            .header(CONTENT_TYPE, "application/octet-stream")
            .body(Full::new(body.to_bytes())),
        Err(_) => response
            .status(StatusCode::BAD_REQUEST)
            .header(CONTENT_TYPE, "text/plain; charset=utf-8")
            .body(Full::new(Bytes::from_static(b"Bad Request\n"))),
    }
}

async fn serve() -> std::io::Result<()> {
    let socket = TcpSocket::new_v4()?;
    #[cfg(not(windows))]
    socket.set_reuseaddr(true)?;
    socket.bind((Ipv4Addr::LOCALHOST, 0).into())?;
    // Use the standard Linux listen backlog for bursts of new connections.
    let listener = socket.listen(4096)?;
    println!("{}", listener.local_addr()?);
    loop {
        let (stream, _) = listener.accept().await?;
        tokio::spawn(async move {
            if let Err(err) = http1::Builder::new()
                .serve_connection(TokioIo::new(stream), service_fn(hello))
                .await
            {
                eprintln!("{err}");
            }
        });
    }
}

fn main() -> std::io::Result<()> {
    tokio::runtime::Builder::new_multi_thread()
        .enable_io()
        .build()?
        .block_on(serve())
}
