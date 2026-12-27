// Synthetic only. Uses the rs-matter 0.5.1 client test APIs and echo fixture
// (Project CHIP Authors, Apache-2.0). No access to deployed fabric storage.
use crate::common::e2e::{im::echo_cluster, new_default_runner};
use crate::lighting::{Command, Controller};
use rs_matter::dm::clusters::app::on_off::OnOffClient as _;
use rs_matter::im::{AttrPath, AttrResp, GenericPath, ImClient, SubscribeOutcome, TxOutcome};
use rs_matter::utils::futures::{block_on, select, Coalesce};
use std::sync::Barrier;

fn sample(label: &str) {
    for file in ["smaps_rollup", "status"] {
        for line in std::fs::read_to_string(format!("/proc/self/{file}"))
            .unwrap()
            .lines()
        {
            if line.starts_with("Pss:") || line.starts_with("VmHWM:") {
                println!("{label} {line}");
            }
        }
    }
}

fn pair(index: usize, barrier: &Barrier) {
    let im = new_default_runner();
    im.add_default_acl();
    let handler = im.handler();
    block_on(
        select(im.run(handler), async {
            let mut lamp = Controller::default();
            lamp.observe(true, 200, 300);
            let exchange = im.initiate_exchange().await?;
            let mut sender = exchange.subscribe_sender().await?;
            let paths = [AttrPath::from_gp(&GenericPath::new(
                Some(0),
                Some(echo_cluster::ID),
                Some(echo_cluster::AttributesDiscriminants::Att1 as u32),
            ))];
            let mut chunk = loop {
                match sender.tx().await? {
                    TxOutcome::BuildRequest(builder) => {
                        sender = builder
                            .keep_subs(true)?
                            .min_int_floor(0)?
                            .max_int_ceil(60)?
                            .attr_requests_from(&paths)?
                            .fabric_filtered(false)?
                            .end()?;
                    }
                    TxOutcome::GotResponse(c) => break c,
                }
            };
            let mut commands = 0;
            loop {
                if let Some(reports) = chunk.response()?.attr_reports {
                    for report in reports.iter() {
                        if let AttrResp::Data(data) = report? {
                            // Map the echo fixture's low byte to synthetic brightness.
                            let level = data.data.u16()? as u8;
                            assert!(matches!(
                                lamp.observe(true, level, 300),
                                Some(Command::Temperature(_))
                            ));
                            commands += 1;
                        }
                    }
                }
                match chunk.complete().await? {
                    SubscribeOutcome::NextChunk(next) => chunk = next,
                    SubscribeOutcome::Established(_) => break,
                }
            }
            assert_eq!(commands, 1);
            for _ in 0..50 {
                im.initiate_exchange().await?.on_off().toggle(1).await?;
            }
            barrier.wait();
            if index == 0 {
                sample("active");
            }
            barrier.wait();
            Ok(())
        })
        .coalesce(),
    )
    .unwrap();
}

#[test]
fn memory() {
    sample("start");
    super::test_case_handshake();
    sample("after-handshake");
    let count: usize = std::env::var("PAIRS")
        .unwrap_or_else(|_| "7".into())
        .parse()
        .unwrap();
    assert!((1..=8).contains(&count));
    let barrier = Barrier::new(count);
    std::thread::scope(|scope| {
        for i in 0..count {
            let b = &barrier;
            scope.spawn(move || pair(i, b));
        }
    });
    sample("end");
}
