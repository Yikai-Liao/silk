use crate::{hashes, mix};
use rayon::prelude::*;
use std::io::ErrorKind;
use std::sync::Arc;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::time::{Duration, Instant};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};

const RECORDS: usize = 1 << 20;
const BUCKETS: usize = 2048;
const SHARDS: usize = 128;

#[derive(Clone, Copy, Default, PartialEq, Eq, Debug)]
struct Aggregate {
    count: u64,
    sum: u64,
}

fn observe(bucket: &mut Aggregate, delta: u32) {
    if delta & 7 == 0 {
        return;
    }
    bucket.count += 1;
    bucket.sum += if delta % 31 == 0 {
        hashes(u64::from(delta), 80) & 0xffff
    } else {
        u64::from(delta)
    };
}

pub(super) fn group_top() -> (f64, f64, u64, usize) {
    let mut rows = Vec::with_capacity(RECORDS);
    let mut reference = vec![Aggregate::default(); BUCKETS];
    for i in 0..RECORDS {
        let value = mix(i as u64);
        let key = (value >> 20) as usize % if value & 7 == 0 { BUCKETS } else { 16 };
        let delta = (value >> 32) as u32;
        rows.push((key as u32, delta));
        observe(&mut reference[key], delta);
    }
    let mut partials = vec![Aggregate::default(); BUCKETS * SHARDS];
    let mut timings = vec![0.0; SHARDS];
    let mut output = vec![Aggregate::default(); BUCKETS];
    let mut order: Vec<usize> = (0..BUCKETS).collect();
    let start = Instant::now();
    partials
        .par_chunks_mut(BUCKETS)
        .zip(rows.par_chunks(RECORDS / SHARDS))
        .zip(timings.par_iter_mut())
        .for_each(|((buckets, rows), timing)| {
            let begin = Instant::now();
            for &(key, delta) in rows {
                observe(&mut buckets[key as usize], delta);
            }
            *timing = begin.elapsed().as_secs_f64() * 1e6;
        });
    output
        .par_chunks_mut(16)
        .enumerate()
        .for_each(|(block, output)| {
            for stripe in partials.chunks_exact(BUCKETS) {
                for (bucket, part) in output.iter_mut().zip(&stripe[block * 16..][..16]) {
                    bucket.count += part.count;
                    bucket.sum += part.sum;
                }
            }
        });
    let key = |index: &usize| (std::cmp::Reverse(output[*index].count), *index);
    order.select_nth_unstable_by_key(32, key);
    order[..32].sort_unstable_by_key(key);
    let elapsed = start.elapsed().as_secs_f64();

    assert_eq!(output, reference);
    let mut expected: Vec<usize> = (0..BUCKETS).collect();
    expected.sort_unstable_by_key(|&i| (std::cmp::Reverse(reference[i].count), i));
    assert_eq!(order[..32], expected[..32]);
    let checksum = order[..32]
        .iter()
        .fold(0, |acc, &i| mix(acc ^ output[i].sum ^ i as u64));
    (
        RECORDS as f64 / elapsed,
        percentile(&mut timings, 0.95),
        checksum,
        SHARDS,
    )
}

const RPC_STREAMS: usize = 64;
const RPC_TURNS: usize = 64;
const HEARTBEATS: usize = 8;
const BROKEN_STREAMS: usize = 4;
const CREDITS: usize = 8;
const MAX_PAYLOAD: usize = 8192;

fn payload_length(id: u32) -> usize {
    [128, 192, 512, 1024, 2048, 4096, 1024, MAX_PAYLOAD][mix(u64::from(id)) as usize & 7]
}

fn marker(id: u32, i: usize) -> u8 {
    (i * 3 + id as usize * 19) as u8
}

fn response(id: u32, bytes: &[u8]) -> u32 {
    let mut sum = 0u64;
    for (i, &byte) in bytes.iter().enumerate() {
        assert_eq!(byte, marker(id, i));
        sum += u64::from(byte);
    }
    hashes(
        sum ^ u64::from(id),
        if mix(u64::from(id)) % 11 == 0 {
            12000
        } else {
            400
        },
    ) as u32
}

fn percentile(values: &mut [f64], fraction: f64) -> f64 {
    assert!(!values.is_empty());
    let offset = (fraction * values.len() as f64).ceil() as usize - 1;
    *values.select_nth_unstable_by(offset, f64::total_cmp).1
}

async fn send(stream: &mut TcpStream, id: u32, scratch: &mut [u8], truncated: bool) {
    let size = payload_length(id);
    let mut header = [0; 8];
    header[..4].copy_from_slice(&id.to_be_bytes());
    header[4..].copy_from_slice(&(size as u32).to_be_bytes());
    let body = &mut scratch[..size];
    for (i, value) in body.iter_mut().enumerate() {
        *value = marker(id, i);
    }
    stream.write_all(&header[..3]).await.unwrap();
    stream.write_all(&header[3..]).await.unwrap();
    stream.write_all(&body[..size / 3]).await.unwrap();
    if !truncated {
        stream.write_all(&body[size / 3..]).await.unwrap();
    }
}

fn finish(finished: &AtomicUsize, start: Instant) -> f64 {
    if finished.fetch_add(1, Ordering::Relaxed) + 1 == RPC_STREAMS + BROKEN_STREAMS {
        start.elapsed().as_secs_f64()
    } else {
        0.0
    }
}

async fn serve(
    mut stream: TcpStream,
    link: usize,
    bridge: bool,
    finished: Arc<AtomicUsize>,
    start: Instant,
) -> (bool, f64) {
    if (RPC_STREAMS..RPC_STREAMS + HEARTBEATS).contains(&link) {
        for _ in 0..RPC_TURNS {
            let mut word = [0; 4];
            stream.read_exact(&mut word).await.unwrap();
            stream.write_all(&word).await.unwrap();
        }
        return (false, 0.0);
    }
    let mut buffer = vec![0; MAX_PAYLOAD];
    for i in 0..RPC_TURNS {
        let mut header = [0; 8];
        stream.read_exact(&mut header).await.unwrap();
        let id = u32::from_be_bytes(header[..4].try_into().unwrap());
        let size = u32::from_be_bytes(header[4..].try_into().unwrap()) as usize;
        assert_eq!(id as usize, link * RPC_TURNS + i);
        assert_eq!(size, payload_length(id));
        let read = stream.read_exact(&mut buffer[..size]).await;
        if link >= RPC_STREAMS + HEARTBEATS {
            assert_eq!(read.unwrap_err().kind(), ErrorKind::UnexpectedEof);
            assert_eq!(i, 0);
            return (true, finish(&finished, start));
        }
        read.unwrap();
        let tag = if bridge {
            let (sender, receiver) = tokio::sync::oneshot::channel();
            let owned = std::mem::take(&mut buffer);
            rayon::spawn(move || {
                let tag = response(id, &owned[..size]);
                let _ = sender.send((owned, tag));
            });
            let (owned, tag) = receiver.await.unwrap();
            buffer = owned;
            tag
        } else {
            response(id, &buffer[..size])
        };
        stream.write_all(&tag.to_be_bytes()).await.unwrap();
    }
    (false, 0.0)
}

async fn client(
    mut stream: TcpStream,
    link: usize,
    start: Instant,
    expected: Arc<Vec<u32>>,
    finished: Arc<AtomicUsize>,
) -> (f64, Vec<f64>) {
    if (RPC_STREAMS..RPC_STREAMS + HEARTBEATS).contains(&link) {
        let mut latency = Vec::with_capacity(RPC_TURNS);
        for i in 0..RPC_TURNS {
            let release = start + Duration::from_millis(i as u64);
            tokio::time::sleep_until(release.into()).await;
            let mut word = (i as u32).to_be_bytes();
            stream.write_all(&word).await.unwrap();
            stream.read_exact(&mut word).await.unwrap();
            assert_eq!(u32::from_be_bytes(word), i as u32);
            latency.push(release.elapsed().as_secs_f64() * 1e6);
        }
        return (0.0, latency);
    }
    let mut buffer = vec![0; MAX_PAYLOAD];
    if link >= RPC_STREAMS + HEARTBEATS {
        send(&mut stream, (link * RPC_TURNS) as u32, &mut buffer, true).await;
        stream.shutdown().await.unwrap();
        return (0.0, Vec::new());
    }
    for first in (0..RPC_TURNS).step_by(CREDITS) {
        for i in first..first + CREDITS {
            send(
                &mut stream,
                (link * RPC_TURNS + i) as u32,
                &mut buffer,
                false,
            )
            .await;
        }
        for i in first..first + CREDITS {
            let mut word = [0; 4];
            stream.read_exact(&mut word).await.unwrap();
            assert_eq!(u32::from_be_bytes(word), expected[link * RPC_TURNS + i]);
        }
    }
    (finish(&finished, start), Vec::new())
}

pub(super) async fn fragmented_rpc(bridge: bool) -> (f64, f64, u64, usize) {
    let listener = TcpListener::bind(("127.0.0.1", 0)).await.unwrap();
    let endpoint = listener.local_addr().unwrap();
    let mut links = Vec::new();
    for _ in 0..RPC_STREAMS + HEARTBEATS + BROKEN_STREAMS {
        let client = TcpStream::connect(endpoint).await.unwrap();
        let (server, _) = listener.accept().await.unwrap();
        client.set_nodelay(true).unwrap();
        server.set_nodelay(true).unwrap();
        links.push((client, server));
    }

    let expected: Arc<Vec<u32>> = Arc::new(
        (0..RPC_STREAMS * RPC_TURNS)
            .map(|i| {
                let id = i as u32;
                let body: Vec<_> = (0..payload_length(id)).map(|j| marker(id, j)).collect();
                response(id, &body)
            })
            .collect(),
    );
    let finished = Arc::new(AtomicUsize::new(0));
    let mut clients = Vec::new();
    let mut servers = Vec::new();
    let start = Instant::now();
    for (link, (left, right)) in links.into_iter().enumerate() {
        clients.push(tokio::spawn(client(
            left,
            link,
            start,
            expected.clone(),
            finished.clone(),
        )));
        servers.push(tokio::spawn(serve(
            right,
            link,
            bridge,
            finished.clone(),
            start,
        )));
    }
    let mut elapsed = 0.0f64;
    let mut latency = Vec::new();
    for task in clients {
        let (duration, timings) = task.await.unwrap();
        elapsed = elapsed.max(duration);
        if !timings.is_empty() {
            latency.push(timings);
        }
    }
    let mut rejected = 0;
    for task in servers {
        let (failed, duration) = task.await.unwrap();
        rejected += usize::from(failed);
        elapsed = elapsed.max(duration);
    }
    assert_eq!(rejected, BROKEN_STREAMS);
    assert_eq!(
        finished.load(Ordering::Relaxed),
        RPC_STREAMS + BROKEN_STREAMS
    );
    let ticks = RPC_TURNS.min((elapsed * 1000.0).ceil() as usize);
    let mut observations: Vec<f64> = latency
        .into_iter()
        .flat_map(|row| row.into_iter().take(ticks))
        .collect();
    let count = RPC_STREAMS * RPC_TURNS;
    (
        count as f64 / elapsed,
        percentile(&mut observations, 0.99),
        count as u64,
        observations.len(),
    )
}
