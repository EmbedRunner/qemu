// SPDX-License-Identifier: GPL-2.0-or-later
use std::io::{self, BufRead, Write};
use std::sync::atomic::{AtomicBool, Ordering};
use std::thread;
use std::time::Duration;

use emrun_transport::{
    CoreEvent, EngineEvent, Incoming, LinkConfig, LinkServer, MmioReply, MmioStatus,
};

fn main() {
    let mut args = std::env::args().skip(1);
    let name = args.next().expect("link name");
    let timer_nmi: bool = args.next().expect("timer control").parse().unwrap();
    let config = LinkConfig {
        sync_events: true,
        ..LinkConfig::new(1)
    };
    let server = LinkServer::create_with(&name, config).expect("create engine link");
    let quit = AtomicBool::new(false);
    let timeout = Duration::from_millis(100);
    thread::scope(|scope| {
        scope.spawn(|| {
            while !quit.load(Ordering::Relaxed) {
                match server.recv(Some(timeout)) {
                    Ok(Some(Incoming::Mmio { cpu, req })) => {
                        assert_eq!((cpu, req.region, req.offset), (0, 0, 0));
                        let mut effects = vec![CoreEvent::SetCpuClock { cpu, hz: 0 }];
                        if timer_nmi {
                            effects.push(CoreEvent::ScheduleTimer {
                                token: 1,
                                at_ns: req.time_ns + 1_000_000,
                            });
                        }
                        server
                            .reply_with(
                                cpu,
                                MmioReply {
                                    seq: req.seq,
                                    status: MmioStatus::Ok,
                                    value: 0,
                                },
                                &effects,
                            )
                            .expect("stop clock in guest MMIO reply");
                    }
                    Ok(Some(Incoming::SyncEvent {
                        cpu,
                        ev: EngineEvent::TimerFired { token: 1, .. },
                    })) => server
                        .reply_sync(cpu, &[CoreEvent::SetIrq { line: 1, level: 1 }])
                        .expect("assert NMI while the clock is stopped"),
                    Ok(Some(Incoming::SyncEvent { cpu, .. })) => {
                        server
                            .reply_sync(cpu, &[])
                            .expect("acknowledge engine event");
                    }
                    Ok(_) => {}
                    Err(emrun_transport::LinkError::PeerClosed) => break,
                    Err(error) => panic!("engine link: {error}"),
                }
            }
        });

        let stdin = io::stdin().lock();
        let mut stdout = io::stdout().lock();
        writeln!(stdout, "ready").unwrap();
        stdout.flush().unwrap();
        for line in stdin.lines() {
            let hz: u64 = line.unwrap().parse().expect("clock frequency");
            server
                .send_timeout(CoreEvent::SetCpuClock { cpu: 0, hz }, timeout)
                .expect("publish requested CPU clock");
            writeln!(stdout, "ok").unwrap();
            stdout.flush().unwrap();
        }
        quit.store(true, Ordering::Relaxed);
    });
}
