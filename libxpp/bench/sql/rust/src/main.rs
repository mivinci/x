// Copyright 2026 The libx++ Authors. All rights reserved.
// Use of this source code is governed by a MIT license that can be
// found in the LICENSE file.

use std::env;
use std::net::IpAddr;
use std::pin::pin;
use std::time::{Duration, Instant};

use futures_util::TryStreamExt;
use tokio::runtime::Builder;
use tokio::sync::watch;
use tokio::task::{JoinHandle, JoinSet};
use tokio_postgres::config::{Host, SslMode};
use tokio_postgres::{Client, Config, NoTls, Row, Statement};

const SINGLE_QUERY: &str = "SELECT CAST($1 AS BIGINT) + 1 AS n";
const STREAM_QUERY: &str =
    "SELECT CAST($1 AS BIGINT) + n AS value FROM generate_series(1, 64) AS g(n) ORDER BY n";
const USAGE: &str = "usage: xpp-sql-tokio --workers N --requests N --warmup N [--rows 1|64]";

fn config() -> Result<Config, &'static str> {
    let url = env::var("XPP_SQL_BENCH_URL").map_err(|_| "set XPP_SQL_BENCH_URL")?;
    if !url.starts_with("postgres://") && !url.starts_with("postgresql://") {
        return Err("expected a PostgreSQL URL in XPP_SQL_BENCH_URL");
    }
    let mut config: Config = url.parse().map_err(|_| "invalid XPP_SQL_BENCH_URL")?;
    let [Host::Tcp(host)] = config.get_hosts() else {
        return Err("expected one TCP host in XPP_SQL_BENCH_URL");
    };
    if (host != "localhost" && !host.parse::<IpAddr>().is_ok_and(|ip| ip.is_loopback()))
        || config.get_hostaddrs().iter().any(|ip| !ip.is_loopback())
    {
        return Err("XPP_SQL_BENCH_URL must use loopback");
    }
    config.ssl_mode(SslMode::Disable);
    Ok(config)
}

fn checked_value(row: &Row, expected: i64) -> Result<i64, &'static str> {
    let value: i64 = row.try_get(0).map_err(|_| "invalid result type")?;
    if value != expected {
        return Err("unexpected query result");
    }
    Ok(value)
}

struct Worker {
    client: Client,
    statement: Statement,
    rows_per_query: usize,
    connection: JoinHandle<Result<(), tokio_postgres::Error>>,
    samples: Vec<Duration>,
    checksum: i64,
}

impl Worker {
    async fn warm(
        config: Config,
        requests: usize,
        warmup: usize,
        rows_per_query: usize,
    ) -> Result<Self, &'static str> {
        let (client, connection) = config
            .connect(NoTls)
            .await
            .map_err(|_| "connection failed")?;
        let connection = tokio::spawn(connection);
        let query = if rows_per_query == 64 {
            STREAM_QUERY
        } else {
            SINGLE_QUERY
        };
        let statement = client.prepare(query).await.map_err(|_| "prepare failed")?;
        let worker = Worker {
            client,
            statement,
            rows_per_query,
            connection,
            samples: Vec::with_capacity(requests),
            checksum: 0,
        };
        for i in 0..warmup {
            worker.execute(i as i64).await?;
        }
        Ok(worker)
    }

    async fn execute(&self, i: i64) -> Result<i64, &'static str> {
        if self.rows_per_query == 1 {
            let row = self
                .client
                .query_one(&self.statement, &[&i])
                .await
                .map_err(|_| "query failed")?;
            return checked_value(&row, i + 1);
        }

        let stream = self
            .client
            .query_raw(&self.statement, [i])
            .await
            .map_err(|_| "query failed")?;
        let mut rows = pin!(stream);
        let mut count = 0;
        let mut sum = 0;
        while let Some(row) = rows.try_next().await.map_err(|_| "row stream failed")? {
            count += 1;
            if count > self.rows_per_query {
                return Err("unexpected row count");
            }
            sum += checked_value(&row, i + count as i64)?;
        }
        if count != self.rows_per_query {
            return Err("unexpected row count");
        }
        Ok(sum)
    }
}

async fn run(
    workers: usize,
    requests: usize,
    warmup: usize,
    rows_per_query: usize,
) -> Result<(), &'static str> {
    let config = config()?;
    let mut warming = JoinSet::new();
    for _ in 0..workers {
        warming.spawn(Worker::warm(
            config.clone(),
            requests,
            warmup,
            rows_per_query,
        ));
    }

    // A watch receiver also sees the start signal if its task is first polled after release.
    let (begin, waiting) = watch::channel(());
    let mut running = JoinSet::new();
    while let Some(result) = warming.join_next().await {
        let mut worker = result.map_err(|_| "warmup task failed")??;
        let mut start = waiting.clone();
        running.spawn(async move {
            start.changed().await.map_err(|_| "start cancelled")?;
            for i in 0..requests {
                let before = Instant::now();
                let sum = worker.execute(i as i64).await?;
                worker.samples.push(before.elapsed());
                worker.checksum += sum;
            }
            Ok::<_, &'static str>((Instant::now(), worker))
        });
    }
    let mut completed = Vec::with_capacity(workers);
    let mut elapsed = Duration::ZERO;
    let start = Instant::now();
    begin.send_replace(());
    while let Some(result) = running.join_next().await {
        let (finished, worker) = result.map_err(|_| "query task failed")??;
        elapsed = elapsed.max(finished - start);
        // Keep every statement and connection alive through the last completion.
        completed.push(worker);
    }

    let mut samples = Vec::with_capacity(workers * requests);
    let mut checksum = 0;
    for worker in completed {
        drop(worker.statement);
        drop(worker.client);
        worker
            .connection
            .await
            .map_err(|_| "connection task failed")?
            .map_err(|_| "connection failed")?;
        samples.extend(worker.samples);
        checksum += worker.checksum;
    }
    samples.sort_unstable();
    let percentile = |p: usize| {
        let rank = (p * samples.len()).div_ceil(100);
        samples[rank - 1].as_nanos() as f64 / 1000.0
    };
    println!(
        concat!(
            "{{\"runtime\":\"Tokio\",\"workers\":{},\"requests\":{},\"warmup\":{},",
            "\"rows_per_query\":{},\"checksum\":{},\"elapsed_ns\":{},",
            "\"p50_us\":{},\"p95_us\":{},\"p99_us\":{}}}"
        ),
        workers,
        samples.len(),
        workers * warmup,
        rows_per_query,
        checksum,
        elapsed.as_nanos(),
        percentile(50),
        percentile(95),
        percentile(99)
    );
    Ok(())
}

fn main() -> Result<(), &'static str> {
    let (mut workers, mut requests, mut warmup, mut rows) = (1, 2048, 128, 1);
    let mut args = env::args().skip(1);
    while let Some(flag) = args.next() {
        let value = args
            .next()
            .ok_or(USAGE)?
            .parse::<u32>()
            .map_err(|_| USAGE)? as usize;
        match flag.as_str() {
            "--workers" => workers = value,
            "--requests" => requests = value,
            "--warmup" => warmup = value,
            "--rows" => rows = value,
            _ => return Err(USAGE),
        }
    }
    if workers == 0 || requests == 0 || warmup == 0 || !matches!(rows, 1 | 64) {
        return Err(USAGE);
    }
    // Bound percentile ranks, warmup totals and twice the signed checksum.
    if requests > usize::MAX / 100 / workers
        || warmup > usize::MAX / workers
        || requests as u64 + rows as u64 > u64::MAX / rows as u64 / (workers * requests) as u64
    {
        return Err(USAGE);
    }
    Builder::new_multi_thread()
        .worker_threads(workers)
        .enable_all()
        .build()
        .map_err(|_| "failed to start Tokio runtime")?
        .block_on(run(workers, requests, warmup, rows))
}
