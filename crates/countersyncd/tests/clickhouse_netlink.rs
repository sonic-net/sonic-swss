//! Real Linux Netlink queue and stock IPFIX fanout, with no kernel module,
//! Redis server, or external ClickHouse instance required.
#![cfg(all(target_os = "linux", feature = "benchmark", feature = "clickhouse"))]

mod ipfix_test_helpers;

use countersyncd::actor::{
    clickhouse_actor::benchmark::input::usersock, data_netlink::DataNetlinkActor, ipfix::IpfixActor,
};
use countersyncd::message::{ipfix::IPFixTemplatesMessage, netlink::NetlinkCommand};
use ipfix_test_helpers::{
    generate_ipfix_records, generate_ipfix_templates, generate_ipfix_templates_with_counter_widths,
    generate_object_metadata,
};
use netlink_sys::{protocols::NETLINK_USERSOCK, Socket, SocketAddr};
use std::sync::Arc;
use tokio::{
    sync::mpsc::channel,
    time::{timeout, Duration},
};

#[tokio::test]
async fn usersock_unicast_decodes_complete_ipfix_above_udp_limit() {
    let mut source = Socket::new(NETLINK_USERSOCK).unwrap();
    let peer = source.bind_auto().unwrap().port_number();
    let (socket, local) = usersock(peer.try_into().unwrap(), 1 << 20).unwrap();
    assert_ne!(local, peer);
    assert_ne!(local, 0);
    source.connect(&SocketAddr::new(local, 0)).unwrap();

    let (commands, command_rx) = channel(1);
    let mut data = DataNetlinkActor::new_benchmark(socket, command_rx, 0x20);
    let (tx, rx) = channel(2);
    data.add_recipient(tx);
    let (templates, template_rx) = channel(1);
    let mut ipfix = IpfixActor::new(template_rx, rx);
    let (out, mut stats) = channel(4);
    let (other, mut second_sink) = channel(4);
    ipfix.add_recipient(out);
    ipfix.add_recipient(other);
    let receiver = tokio::spawn(DataNetlinkActor::run(data));
    let decoder = tokio::spawn(IpfixActor::run(ipfix));

    let first = generate_ipfix_templates(8160, 300);
    let mut widths = vec![8; 4888];
    widths[..2].fill(4);
    let second = generate_ipfix_templates_with_counter_widths(&widths, 301);
    let combined = [first.as_slice(), &second].concat();
    let (names, ids) = generate_object_metadata(8160);
    templates
        .send(IPFixTemplatesMessage::new(
            "unicast".into(),
            Arc::new(combined.clone()),
            Some(names),
            Some(ids),
        ))
        .await
        .unwrap();
    // Capacity one: the decoder consumes the update before reading more data.
    drop(templates.reserve().await.unwrap());

    for (template, size, widths) in [
        (&first, 65_328, &[8160usize][..]),
        (&combined, 104_452, &[8160usize, 4888][..]),
    ] {
        let mut packet = vec![0u8; 20];
        packet.extend(generate_ipfix_records(template));
        assert_eq!(packet.len(), size);
        packet[..4].copy_from_slice(&(size as u32).to_ne_bytes());
        packet[12..16].copy_from_slice(&peer.to_ne_bytes());
        packet[16..18].copy_from_slice(&[1, 1]);
        // Reject the wrong family without poisoning the following datagram.
        for family in [0x21u16, 0x20] {
            packet[4..6].copy_from_slice(&family.to_ne_bytes());
            assert_eq!(source.send(&packet, libc::MSG_DONTWAIT).unwrap(), size);
        }
        let mut index = 0;
        while index < widths.len() {
            let batch = timeout(Duration::from_secs(2), stats.recv())
                .await
                .unwrap()
                .unwrap();
            let copy = timeout(Duration::from_secs(2), second_sink.recv())
                .await
                .unwrap()
                .unwrap();
            assert!(Arc::ptr_eq(&batch, &copy));
            for row in batch.iter() {
                assert_eq!(row.observation_time, index as u64 + 1);
                assert_eq!(row.stats.len(), widths[index]);
                for (field, stat) in row.stats.iter().enumerate() {
                    assert_eq!(stat.type_id, field as u32 + 1);
                    assert_eq!(stat.stat_id, field as u32 + 1);
                    assert_eq!(stat.counter, row.observation_time + field as u64);
                }
                index += 1;
            }
        }
    }
    commands.send(NetlinkCommand::Close).await.unwrap();
    timeout(Duration::from_secs(2), receiver)
        .await
        .unwrap()
        .unwrap();
    timeout(Duration::from_secs(2), decoder)
        .await
        .unwrap()
        .unwrap();
    assert!(stats.recv().await.is_none());
}
