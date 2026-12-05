mod scenarios;

use rayon::prelude::*;
use std::hint::black_box;
use std::sync::Arc;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::time::{Duration, Instant};
use tokio::io::{AsyncReadExt, AsyncWriteExt};

const TURNS: usize = 128;
const PINGS: usize = 200000;

fn mix(mut x: u64) -> u64 {
    x = x.wrapping_add(0x9e3779b97f4a7c15);
    x = (x ^ (x >> 30)).wrapping_mul(0xbf58476d1ce4e5b9);
    x = (x ^ (x >> 27)).wrapping_mul(0x94d049bb133111eb);
    x ^ (x >> 31)
}

#[inline(never)]
fn hashes(mut value: u64, n: u32) -> u64 {
    for _ in 0..n {
        value = mix(value);
    }
    value
}

async fn coro_chain_leaf(x: u64) -> u64 {
    tokio::task::yield_now().await;
    mix(x)
}

async fn coro_chain_step(x: u64) -> u64 {
    let a = coro_chain_leaf(x).await;
    coro_chain_leaf(a ^ 0x55aa55aa).await
}

async fn coro_micro() -> (f64, f64, u64, usize) {
    const TASKS: usize = 50_000;
    let start = Instant::now();
    let mut handles = Vec::with_capacity(TASKS);
    for i in 0..TASKS {
        handles.push(tokio::spawn(coro_chain_step(i as u64)));
    }
    let mut checksum = 0u64;
    for h in handles {
        checksum = checksum.wrapping_add(h.await.unwrap());
    }
    let elapsed_ns = start.elapsed().as_nanos() as f64;
    (elapsed_ns / TASKS as f64, 1e9 * TASKS as f64 / elapsed_ns, checksum, TASKS)
}

fn cpu(workload: u32) -> (f64, f64, u64) {
    match workload {
        1 => {
            let a: Vec<f32> = (0..512).map(|i| (i % 17) as f32 / 16.0).collect();
            let start = Instant::now();
            let mut total = 0.0f64;
            for _ in 0..100000 {
                let value: f32 = black_box(&a).par_iter().with_min_len(512).map(|x| x * x).sum();
                total += f64::from(value);
            }
            (start.elapsed().as_nanos() as f64 / 100000.0, 0.0, (total * 256.0) as u64)
        }
        2 => {
            let n = 1 << 24;
            let a: Vec<f32> = (0..n).map(|i| (i % 17) as f32 / 16.0).collect();
            let b: Vec<f32> = (0..n).map(|i| (i % 13) as f32 / 16.0).collect();
            let start = Instant::now();
            let answer: f32 = a.par_chunks(65536).zip(b.par_chunks(65536)).map(|(x, y)| {
                let mut partial = [0.0f32; 8];
                for (left, right) in x.chunks_exact(8).zip(y.chunks_exact(8)) {
                    for k in 0..8 {
                        partial[k] += left[k] * right[k];
                    }
                }
                partial.iter().sum::<f32>()
            }).sum();
            let time = start.elapsed().as_nanos() as f64;
            assert!((f64::from(answer) - 3145727.8125).abs() <= 2.0);
            (time / 1e6, (n * 8) as f64 / time, answer as u64)
        }
        _ => {
            let mut order: Vec<usize> = (0..4096).collect();
            let mut rng = 817426;
            for i in (1..order.len()).rev() {
                rng = mix(rng);
                order.swap(i, (rng % (i as u64 + 1)) as usize);
            }
            let mut work = vec![20; 4096];
            for &i in &order[..205] {
                work[i] = 50000;
            }
            let start = Instant::now();
            let sum = work.par_iter().with_min_len(16).enumerate().map(|(i, n)| hashes(i as u64, *n))
                .reduce(|| 0, u64::wrapping_add);
            (start.elapsed().as_secs_f64() * 1000.0, 0.0, sum)
        }
    }
}

#[cfg(target_os = "linux")]
fn rss() -> i64 {
    std::fs::read_to_string("/proc/self/status").unwrap().lines().find_map(|line| {
        line.strip_prefix("VmRSS:").map(|value| value.split_whitespace().next().unwrap()
                                      .parse::<i64>().unwrap() * 1024)
    }).unwrap()
}

#[cfg(target_os = "macos")]
fn rss() -> i64 {
    #[repr(C)]
    struct MachTaskBasicInfo {
        virtual_size: u64,
        resident_size: u64,
        resident_size_max: u64,
        user_time: [u32; 2],
        system_time: [u32; 2],
        policy: i32,
        suspend_count: i32,
    }
    unsafe extern "C" {
        static mach_task_self_: u32;
        fn task_info(
            target_task: u32,
            flavor: u32,
            task_info_out: *mut MachTaskBasicInfo,
            task_info_out_cnt: *mut u32,
        ) -> i32;
    }
    const MACH_TASK_BASIC_INFO: u32 = 20;
    let mut info = std::mem::MaybeUninit::<MachTaskBasicInfo>::zeroed();
    let mut count = (std::mem::size_of::<MachTaskBasicInfo>() / std::mem::size_of::<u32>()) as u32;
    let kr = unsafe { task_info(mach_task_self_, MACH_TASK_BASIC_INFO, info.as_mut_ptr(), &mut count) };
    assert_eq!(kr, 0);
    unsafe { info.assume_init().resident_size as i64 }
}

fn raise_nofile_limit() {
    unsafe {
        let mut cur = std::mem::MaybeUninit::<libc::rlimit>::zeroed();
        if libc::getrlimit(libc::RLIMIT_NOFILE, cur.as_mut_ptr()) == 0 {
            let mut lim = cur.assume_init();
            let cap: libc::rlim_t = if cfg!(target_os = "macos") { 10240 } else { 65536 };
            let target = if lim.rlim_max == libc::RLIM_INFINITY {
                cap
            } else {
                lim.rlim_max.min(cap)
            };
            if lim.rlim_cur < target {
                lim.rlim_cur = target;
                let _ = libc::setrlimit(libc::RLIMIT_NOFILE, &lim);
            }
        }
    }
}

async fn memory() -> ! {
    const COUNT: usize = 50000;
    tokio::time::sleep(Duration::from_millis(1)).await;
    let before = rss();
    let parked = Arc::new(AtomicUsize::new(0));
    for _ in 0..COUNT {
        let parked = parked.clone();
        tokio::spawn(async move {
            parked.fetch_add(1, Ordering::Release);
            tokio::time::sleep(Duration::from_secs(3600)).await;
        });
    }
    while parked.load(Ordering::Acquire) != COUNT {
        tokio::time::sleep(Duration::from_millis(1)).await;
    }
    tokio::time::sleep(Duration::from_millis(100)).await;
    println!("{:.12},0,{COUNT},{COUNT},0,0", (rss() - before) as f64 / COUNT as f64);
    std::process::exit(0);
}

async fn networking(workload: u32, bridge: bool, rounds: u32) -> (f64, f64, u64, usize) {
    let load = if workload == 4 { 512 } else { 256 };
    let count = if workload == 4 { load } else { load + 8 };
    let mut clients = Vec::with_capacity(count);
    let mut servers = Vec::with_capacity(count);
    let mut links = Vec::with_capacity(count);
    for _ in 0..count {
        links.push(tokio::net::UnixStream::pair().unwrap());
    }
    let expected = Arc::new(std::array::from_fn::<u8, 256, _>(|i| {
        if workload == 5 { hashes(i as u64, rounds) as u8 } else { i as u8 }
    }));
    let finished = Arc::new(AtomicUsize::new(0));
    let start = Instant::now();
    for (i, (mut left, mut right)) in links.into_iter().enumerate() {
        let probe = i >= load;
        let turns = if workload == 4 { PINGS / count + usize::from(i < PINGS % count) } else { TURNS };
        let size = if workload == 4 || probe { 64 } else { 128 };
        servers.push(tokio::spawn(async move {
            let mut bytes = [0; 128];
            for _ in 0..turns {
                right.read_exact(&mut bytes[..size]).await.unwrap();
                if workload == 5 && !probe {
                    let seed = u64::from(bytes[0]);
                    bytes[0] = if bridge {
                        let (send, receive) = tokio::sync::oneshot::channel();
                        rayon::spawn(move || { let _ = send.send(hashes(seed, rounds)); });
                        receive.await.unwrap() as u8
                    } else {
                        hashes(seed, rounds) as u8
                    };
                }
                right.write_all(&bytes[..64]).await.unwrap();
            }
        }));
        let finished = Arc::clone(&finished);
        let expected = Arc::clone(&expected);
        clients.push(tokio::spawn(async move {
            let mut samples = Vec::with_capacity(if probe || workload == 4 { turns } else { 0 });
            let mut bytes = [0; 128];
            for i in 0..turns {
                if probe {
                    tokio::time::sleep(Duration::from_millis(1)).await;
                }
                bytes[0] = i as u8;
                let measured = workload == 4 || probe && finished.load(Ordering::Relaxed) < load;
                let begun = Instant::now();
                left.write_all(&bytes[..size]).await.unwrap();
                left.read_exact(&mut bytes[..64]).await.unwrap();
                let latency = begun.elapsed().as_secs_f64() * 1e6;
                let target = if probe { i as u8 } else { expected[i % 256] };
                assert_eq!(bytes[0], target);
                if measured {
                    samples.push(latency);
                }
            }
            let last = !probe && finished.fetch_add(1, Ordering::Relaxed) + 1 == load;
            let elapsed = if last { start.elapsed().as_secs_f64() } else { 0.0 };
            (elapsed, samples)
        }));
    }
    let mut elapsed: f64 = 0.0;
    let mut samples = Vec::new();
    for client in clients {
        let (duration, values) = client.await.unwrap();
        elapsed = elapsed.max(duration);
        samples.extend(values);
    }
    for server in servers {
        server.await.unwrap();
    }
    samples.sort_unstable_by(f64::total_cmp);
    assert!(!samples.is_empty());
    if workload == 4 { assert_eq!(samples.len(), PINGS); }
    let p = if workload == 4 { 0.5 } else { 0.99 };
    let latency = samples[(p * samples.len() as f64).ceil() as usize - 1];
    let total = if workload == 4 { PINGS } else { load * TURNS };
    (total as f64 / elapsed, latency, total as u64, samples.len())
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    assert_eq!(args.len(), 6);
    let workload: u32 = args[1].parse().unwrap();
    let engine = args[2].as_str();
    let threads: usize = args[3].parse().unwrap();
    let samples: usize = args[4].parse().unwrap();
    let rounds: u32 = args[5].parse().unwrap();
    if engine != "tokio" {
        rayon::ThreadPoolBuilder::new().num_threads(threads).build_global().unwrap();
    }
    if (1..=3).contains(&workload) || workload == 8 {
        for _ in 0..samples {
            let (a, b, c, observations) = if workload == 8 {
                scenarios::group_top()
            } else {
                let (a, b, c) = cpu(workload);
                (a, b, c, 0)
            };
            println!("{a:.12},{b:.12},{c},{observations},0,0");
        }
        return;
    }
    if workload == 4 || workload == 5 || workload == 9 {
        raise_nofile_limit();
    }
    let runtime = tokio::runtime::Builder::new_multi_thread().worker_threads(threads)
        .enable_all().build().unwrap();
    runtime.block_on(async {
        if workload == 7 {
            memory().await;
        }
        for _ in 0..samples {
            let bridge = engine == "tokio-rayon";
            let (a, b, c, observed) = if workload == 0 {
                coro_micro().await
            } else if workload == 9 {
                scenarios::fragmented_rpc(bridge).await
            } else {
                networking(workload, bridge, rounds).await
            };
            println!("{a:.12},{b:.12},{c},{observed},0,0");
        }
    });
}
