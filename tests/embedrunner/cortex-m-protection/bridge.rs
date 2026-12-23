// SPDX-License-Identifier: GPL-2.0-or-later
use std::io::{self, Write};
use std::time::Duration;

use emrun_transport::{
    CoreEvent, Incoming, LinkConfig, LinkServer, MMIO_ATTR_FETCH, MMIO_ATTR_SECURE,
    MMIO_ATTR_VALID, MMIO_REGION_MEMORY_FAULT, MmioReply, MmioStatus,
};

const DATA: u64 = 0x2000_1000;
const CODE: u64 = 0x2000_2000;
const CHILD: u64 = 0x2000_3000;
const FAULT: u32 = MMIO_REGION_MEMORY_FAULT;
const S: u8 = MMIO_ATTR_VALID | MMIO_ATTR_SECURE;

fn main() {
    let name = std::env::args().nth(1).expect("link name");
    let server = LinkServer::create_with(&name, LinkConfig::new(1)).expect("create engine link");
    let expected = [
        (FAULT, 0x2000_0402, 0, false, S),
        (0, 0, 0, true, S),
        (FAULT, DATA, 0, false, S),
        (FAULT, DATA, 0, true, S),
        (FAULT, CODE, 0, false, S | MMIO_ATTR_FETCH),
        (0, 0, 0, true, S),
        (FAULT, CHILD, 0, false, MMIO_ATTR_VALID),
        (1, 4, 0, false, S),
        (0, 0, 1, false, S),
        (2, 0, 0, true, S),
        (2, 4, 0, true, S),
        (2, 0, 1, false, S),
        (2, 4, 1, false, S),
        (2, 8, 0, true, S),
        (0, 0, 0, false, S),
        (0, 0, 0, true, S),
    ];
    println!("ready");
    io::stdout().flush().unwrap();
    let mut next = 0;
    loop {
        let frame = server
            .recv(Some(Duration::from_secs(8)))
            .expect("engine link")
            .expect("engine event timed out");
        let Incoming::Mmio { cpu, req } = frame else {
            continue;
        };
        assert_eq!(cpu, 0);
        assert_eq!(
            (req.region, req.offset, req.view, req.is_write, req.attrs),
            expected[next],
            "request {next}: {req:?}"
        );
        if req.attrs & MMIO_ATTR_FETCH != 0 {
            assert_eq!(req.pc, Some(CODE));
        } else {
            assert!(
                req.pc.is_some_and(|pc| pc < 0x10000),
                "guest PC {:?}",
                req.pc
            );
        }
        if req.region == 2 {
            assert_eq!(req.size.bytes(), 4);
        }
        let (status, value, effects) = match next {
            1 | 5 => {
                assert_eq!(req.value, if next == 1 { 1 } else { 2 });
                let effects = vec![
                    CoreEvent::MemoryPermissions {
                        addr: DATA,
                        len: 0x1000,
                        rights: if next == 1 { 0x27 } else { 0x3f },
                    },
                    CoreEvent::MemoryPermissions {
                        addr: CODE,
                        len: 0x1000,
                        rights: if next == 1 { 0x1f } else { 0x3f },
                    },
                ];
                (MmioStatus::Ok, 0, effects)
            }
            7 => (MmioStatus::Ok, 0xcc, vec![]),
            9 | 10 => {
                assert_eq!(req.value, if next == 9 { 0xdead_beef } else { 0x1234_5678 });
                (MmioStatus::Ok, 0, vec![])
            }
            11 => (MmioStatus::Ok, 17, vec![]),
            12 => (MmioStatus::Ok, 34, vec![]),
            14 => {
                assert_eq!(req.size.bytes(), 8);
                (MmioStatus::Ok, (68 << 32) | 51, vec![])
            }
            15 => {
                assert_eq!(req.value, 3);
                (MmioStatus::Ok, 0, vec![])
            }
            _ => (MmioStatus::Denied, 0, vec![]),
        };
        server
            .reply_with(
                cpu,
                MmioReply {
                    seq: req.seq,
                    status,
                    value,
                },
                &effects,
            )
            .expect("MMIO reply");
        next += 1;
        if next == expected.len() {
            break;
        }
    }
    /* Keep the peer alive until QEMU has consumed its final MMIO reply. */
    let _ = io::stdin().read_line(&mut String::new());
}
