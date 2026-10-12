//! Capability-gated IPv4 networking core.
//!
//! Emuru intentionally does not expose ambient POSIX sockets. A process that
//! holds the network capability may bind a UDP port; ownership is recorded by
//! principal and every send/receive is checked against that owner. The packet
//! core implements Ethernet II, ARP, IPv4, ICMP echo and UDP. A VirtIO-net
//! backend supplies/consumes Ethernet frames, while loopback works without any
//! hardware.

use crate::objects::{AuthorityRecord, EmuruHandle, PolicyId, PrincipalId};
use crate::sync::Spinlock;
use alloc::boxed::Box;
use alloc::collections::{BTreeMap, VecDeque};
use alloc::vec;
use alloc::vec::Vec;
use core::sync::atomic::{AtomicPtr, Ordering};

pub const NETWORK_BIND_OPERATION: u8 = 1;
pub const NETWORK_SEND_OPERATION: u8 = 2;
pub const NETWORK_RECV_OPERATION: u8 = 3;
pub const NETWORK_UNBIND_OPERATION: u8 = 4;
pub const NETWORK_INFO_OPERATION: u8 = 5;
pub const NETWORK_CONFIGURE_OPERATION: u8 = 6;

pub const NETWORK_BIND_RIGHT: u64 = 1 << 0;
pub const NETWORK_SEND_RIGHT: u64 = 1 << 1;
pub const NETWORK_RECV_RIGHT: u64 = 1 << 2;
pub const NETWORK_CONFIGURE_RIGHT: u64 = 1 << 3;
pub const NETWORK_RIGHTS: u64 = NETWORK_BIND_RIGHT | NETWORK_SEND_RIGHT | NETWORK_RECV_RIGHT;
pub const NETWORK_ADMIN_RIGHTS: u64 = NETWORK_RIGHTS | NETWORK_CONFIGURE_RIGHT;

pub const MAX_UDP_PAYLOAD: usize = 1472;
const MAX_ENDPOINTS: usize = 256;
const MAX_QUEUE_DEPTH: usize = 64;
const ETHERNET_HEADER: usize = 14;
const IPV4_HEADER: usize = 20;
const UDP_HEADER: usize = 8;
const TYPE_ARP: u16 = 0x0806;
const TYPE_IPV4: u16 = 0x0800;
const PROTO_ICMP: u8 = 1;
const PROTO_UDP: u8 = 17;
const NETWORK_POLICY: u64 = 0x454d_5552_4e45_5401;

#[repr(C, packed)]
#[derive(Clone, Copy)]
pub struct NetworkRequest {
    pub version: u16,
    pub operation: u16,
    pub local_port: u16,
    pub remote_port: u16,
    pub remote_address: [u8; 4],
    pub source_address: [u8; 4],
    pub buffer: u64,
    pub length: u32,
    pub actual: u32,
    pub flags: u32,
    pub reserved: u32,
}

impl NetworkRequest {
    pub const VERSION: u16 = 1;
}

#[repr(C, packed)]
#[derive(Clone, Copy, Default)]
pub struct NetworkInfo {
    pub mac: [u8; 6],
    pub link_up: u8,
    pub configured: u8,
    pub address: [u8; 4],
    pub netmask: [u8; 4],
    pub gateway: [u8; 4],
    pub rx_packets: u64,
    pub tx_packets: u64,
    pub dropped_packets: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum NetError {
    Unavailable,
    Invalid,
    Permission,
    AddressInUse,
    NotBound,
    WouldBlock,
    QueueFull,
    PacketTooLarge,
    ResolutionPending,
    LinkFailure,
}

#[derive(Clone)]
pub struct Datagram {
    pub source_address: [u8; 4],
    pub source_port: u16,
    pub payload: Vec<u8>,
}

struct Endpoint {
    owner: u64,
    queue: VecDeque<Datagram>,
}

#[derive(Clone, Copy)]
struct InterfaceConfig {
    mac: [u8; 6],
    address: [u8; 4],
    netmask: [u8; 4],
    gateway: [u8; 4],
    link_up: bool,
    configured: bool,
}

impl InterfaceConfig {
    const fn empty() -> Self {
        Self {
            mac: [0; 6],
            address: [0; 4],
            netmask: [0; 4],
            gateway: [0; 4],
            link_up: false,
            configured: false,
        }
    }
}

struct NetworkState {
    interface: InterfaceConfig,
    endpoints: BTreeMap<u16, Endpoint>,
    arp: BTreeMap<u32, [u8; 6]>,
    ipv4_id: u16,
    rx_packets: u64,
    tx_packets: u64,
    dropped_packets: u64,
}

impl NetworkState {
    const fn new() -> Self {
        Self {
            interface: InterfaceConfig::empty(),
            endpoints: BTreeMap::new(),
            arp: BTreeMap::new(),
            ipv4_id: 1,
            rx_packets: 0,
            tx_packets: 0,
            dropped_packets: 0,
        }
    }
}

static STATE: Spinlock<NetworkState> = Spinlock::new(NetworkState::new());
static AUTHORITY: AtomicPtr<AuthorityRecord> = AtomicPtr::new(core::ptr::null_mut());

pub fn authority() -> &'static AuthorityRecord {
    let existing = AUTHORITY.load(Ordering::Acquire);
    if !existing.is_null() {
        return unsafe { &*existing };
    }
    let object = EmuruHandle::new(0, crate::objects::TYPE_ID_NETWORK_STACK, 1);
    let policy = PolicyId::new(NETWORK_POLICY).unwrap();
    let leaked = Box::into_raw(Box::new(AuthorityRecord::new(object, policy, 1).unwrap()));
    match AUTHORITY.compare_exchange(
        core::ptr::null_mut(), leaked, Ordering::AcqRel, Ordering::Acquire,
    ) {
        Ok(_) => unsafe { &*leaked },
        Err(winner) => {
            unsafe { drop(Box::from_raw(leaked)); }
            unsafe { &*winner }
        }
    }
}

pub fn set_link(mac: [u8; 6], up: bool) {
    let mut state = STATE.lock();
    state.interface.mac = mac;
    state.interface.link_up = up;
}

pub fn configure_ipv4(address: [u8; 4], netmask: [u8; 4], gateway: [u8; 4]) -> Result<(), NetError> {
    if address == [0; 4] || netmask == [0; 4] {
        return Err(NetError::Invalid);
    }
    let mut state = STATE.lock();
    state.interface.address = address;
    state.interface.netmask = netmask;
    state.interface.gateway = gateway;
    state.interface.configured = true;
    Ok(())
}

pub fn info() -> NetworkInfo {
    let state = STATE.lock();
    NetworkInfo {
        mac: state.interface.mac,
        link_up: state.interface.link_up as u8,
        configured: state.interface.configured as u8,
        address: state.interface.address,
        netmask: state.interface.netmask,
        gateway: state.interface.gateway,
        rx_packets: state.rx_packets,
        tx_packets: state.tx_packets,
        dropped_packets: state.dropped_packets,
    }
}

pub fn bind(subject: PrincipalId, port: u16) -> Result<(), NetError> {
    if port == 0 { return Err(NetError::Invalid); }
    let mut state = STATE.lock();
    if state.endpoints.len() >= MAX_ENDPOINTS && !state.endpoints.contains_key(&port) {
        return Err(NetError::QueueFull);
    }
    if let Some(endpoint) = state.endpoints.get(&port) {
        return if endpoint.owner == subject.get() { Ok(()) } else { Err(NetError::AddressInUse) };
    }
    state.endpoints.insert(port, Endpoint { owner: subject.get(), queue: VecDeque::new() });
    Ok(())
}

pub fn unbind(subject: PrincipalId, port: u16) -> Result<(), NetError> {
    let mut state = STATE.lock();
    match state.endpoints.get(&port) {
        Some(endpoint) if endpoint.owner == subject.get() => {
            state.endpoints.remove(&port);
            Ok(())
        }
        Some(_) => Err(NetError::Permission),
        None => Err(NetError::NotBound),
    }
}

pub fn release_principal(subject: PrincipalId) {
    let owner = subject.get();
    STATE.lock().endpoints.retain(|_, endpoint| endpoint.owner != owner);
}

pub fn recv_udp(subject: PrincipalId, port: u16) -> Result<Datagram, NetError> {
    poll_device();
    let mut state = STATE.lock();
    let endpoint = state.endpoints.get_mut(&port).ok_or(NetError::NotBound)?;
    if endpoint.owner != subject.get() { return Err(NetError::Permission); }
    endpoint.queue.pop_front().ok_or(NetError::WouldBlock)
}

pub fn send_udp(
    subject: PrincipalId,
    local_port: u16,
    destination: [u8; 4],
    destination_port: u16,
    payload: &[u8],
) -> Result<(), NetError> {
    if destination_port == 0 || payload.len() > MAX_UDP_PAYLOAD {
        return Err(if payload.len() > MAX_UDP_PAYLOAD { NetError::PacketTooLarge } else { NetError::Invalid });
    }
    {
        let state = STATE.lock();
        let endpoint = state.endpoints.get(&local_port).ok_or(NetError::NotBound)?;
        if endpoint.owner != subject.get() { return Err(NetError::Permission); }
    }
    if destination[0] == 127 {
        return deliver_udp([127, 0, 0, 1], local_port, destination_port, payload);
    }
    send_external_udp(local_port, destination, destination_port, payload)
}

fn deliver_udp(source: [u8; 4], source_port: u16, destination_port: u16, payload: &[u8]) -> Result<(), NetError> {
    let mut state = STATE.lock();
    let Some(endpoint) = state.endpoints.get_mut(&destination_port) else {
        return Ok(()); // UDP drop when no receiver is bound.
    };
    if endpoint.queue.len() >= MAX_QUEUE_DEPTH {
        state.dropped_packets = state.dropped_packets.saturating_add(1);
        return Err(NetError::QueueFull);
    }
    endpoint.queue.push_back(Datagram {
        source_address: source,
        source_port,
        payload: payload.to_vec(),
    });
    Ok(())
}

fn ip_u32(address: [u8; 4]) -> u32 { u32::from_be_bytes(address) }
fn same_subnet(a: [u8; 4], b: [u8; 4], mask: [u8; 4]) -> bool {
    ip_u32(a) & ip_u32(mask) == ip_u32(b) & ip_u32(mask)
}

fn send_external_udp(local_port: u16, destination: [u8; 4], destination_port: u16, payload: &[u8]) -> Result<(), NetError> {
    let (interface, mac, ipv4_id) = {
        let mut state = STATE.lock();
        let interface = state.interface;
        if !interface.link_up { return Err(NetError::Unavailable); }
        if !interface.configured { return Err(NetError::Unavailable); }
        let next_hop = if destination == [255,255,255,255] {
            destination
        } else if same_subnet(interface.address, destination, interface.netmask) {
            destination
        } else {
            interface.gateway
        };
        let mac = if destination == [255,255,255,255] {
            [0xff; 6]
        } else if let Some(mac) = state.arp.get(&ip_u32(next_hop)).copied() {
            mac
        } else {
            drop(state);
            send_arp_request(next_hop)?;
            return Err(NetError::ResolutionPending);
        };
        let id = state.ipv4_id;
        state.ipv4_id = state.ipv4_id.wrapping_add(1).max(1);
        (interface, mac, id)
    };

    let udp_len = UDP_HEADER + payload.len();
    let ip_len = IPV4_HEADER + udp_len;
    let mut frame = vec![0u8; ETHERNET_HEADER + ip_len];
    frame[0..6].copy_from_slice(&mac);
    frame[6..12].copy_from_slice(&interface.mac);
    frame[12..14].copy_from_slice(&TYPE_IPV4.to_be_bytes());
    let ip = &mut frame[ETHERNET_HEADER..];
    ip[0] = 0x45;
    ip[1] = 0;
    ip[2..4].copy_from_slice(&(ip_len as u16).to_be_bytes());
    ip[4..6].copy_from_slice(&ipv4_id.to_be_bytes());
    ip[6..8].copy_from_slice(&0x4000u16.to_be_bytes()); // don't fragment
    ip[8] = 64;
    ip[9] = PROTO_UDP;
    ip[12..16].copy_from_slice(&interface.address);
    ip[16..20].copy_from_slice(&destination);
    let checksum = internet_checksum(&ip[..IPV4_HEADER]);
    ip[10..12].copy_from_slice(&checksum.to_be_bytes());
    let udp = &mut ip[IPV4_HEADER..];
    udp[0..2].copy_from_slice(&local_port.to_be_bytes());
    udp[2..4].copy_from_slice(&destination_port.to_be_bytes());
    udp[4..6].copy_from_slice(&(udp_len as u16).to_be_bytes());
    // IPv4 permits UDP checksum zero. Keep the fast path allocation-free from
    // pseudo-header construction; receive still validates IPv4/header lengths.
    udp[6..8].copy_from_slice(&0u16.to_be_bytes());
    udp[UDP_HEADER..].copy_from_slice(payload);
    crate::driver::virtio_net::transmit(&frame).map_err(|_| NetError::LinkFailure)?;
    let mut state = STATE.lock();
    state.tx_packets = state.tx_packets.saturating_add(1);
    Ok(())
}

fn send_arp_request(target: [u8; 4]) -> Result<(), NetError> {
    let interface = STATE.lock().interface;
    if !interface.link_up || !interface.configured { return Err(NetError::Unavailable); }
    let mut frame = [0u8; 42];
    frame[0..6].fill(0xff);
    frame[6..12].copy_from_slice(&interface.mac);
    frame[12..14].copy_from_slice(&TYPE_ARP.to_be_bytes());
    let arp = &mut frame[14..];
    arp[0..2].copy_from_slice(&1u16.to_be_bytes());
    arp[2..4].copy_from_slice(&TYPE_IPV4.to_be_bytes());
    arp[4] = 6; arp[5] = 4;
    arp[6..8].copy_from_slice(&1u16.to_be_bytes());
    arp[8..14].copy_from_slice(&interface.mac);
    arp[14..18].copy_from_slice(&interface.address);
    arp[18..24].fill(0);
    arp[24..28].copy_from_slice(&target);
    crate::driver::virtio_net::transmit(&frame).map_err(|_| NetError::LinkFailure)
}

pub fn ingest_ethernet(frame: &[u8]) {
    if frame.len() < ETHERNET_HEADER { return drop_packet(); }
    let interface = STATE.lock().interface;
    let destination = &frame[0..6];
    if destination != interface.mac && destination != [0xff;6] { return; }
    let ethertype = u16::from_be_bytes([frame[12], frame[13]]);
    match ethertype {
        TYPE_ARP => ingest_arp(&frame[ETHERNET_HEADER..]),
        TYPE_IPV4 => ingest_ipv4(&frame[ETHERNET_HEADER..]),
        _ => {}
    }
    let mut state = STATE.lock();
    state.rx_packets = state.rx_packets.saturating_add(1);
}

fn ingest_arp(packet: &[u8]) {
    if packet.len() < 28
        || u16::from_be_bytes([packet[0],packet[1]]) != 1
        || u16::from_be_bytes([packet[2],packet[3]]) != TYPE_IPV4
        || packet[4] != 6 || packet[5] != 4
    { return drop_packet(); }
    let operation = u16::from_be_bytes([packet[6], packet[7]]);
    let sender_mac: [u8;6] = packet[8..14].try_into().unwrap();
    let sender_ip: [u8;4] = packet[14..18].try_into().unwrap();
    let target_ip: [u8;4] = packet[24..28].try_into().unwrap();
    STATE.lock().arp.insert(ip_u32(sender_ip), sender_mac);
    let interface = STATE.lock().interface;
    if operation == 1 && interface.configured && target_ip == interface.address {
        let mut frame = [0u8; 42];
        frame[0..6].copy_from_slice(&sender_mac);
        frame[6..12].copy_from_slice(&interface.mac);
        frame[12..14].copy_from_slice(&TYPE_ARP.to_be_bytes());
        let arp = &mut frame[14..];
        arp[0..2].copy_from_slice(&1u16.to_be_bytes());
        arp[2..4].copy_from_slice(&TYPE_IPV4.to_be_bytes());
        arp[4]=6; arp[5]=4; arp[6..8].copy_from_slice(&2u16.to_be_bytes());
        arp[8..14].copy_from_slice(&interface.mac);
        arp[14..18].copy_from_slice(&interface.address);
        arp[18..24].copy_from_slice(&sender_mac);
        arp[24..28].copy_from_slice(&sender_ip);
        let _ = crate::driver::virtio_net::transmit(&frame);
    }
}

fn ingest_ipv4(packet: &[u8]) {
    if packet.len() < IPV4_HEADER || packet[0] >> 4 != 4 { return drop_packet(); }
    let ihl = ((packet[0] & 0xf) as usize) * 4;
    if ihl < IPV4_HEADER || ihl > packet.len() { return drop_packet(); }
    let total = u16::from_be_bytes([packet[2],packet[3]]) as usize;
    if total < ihl || total > packet.len() || internet_checksum(&packet[..ihl]) != 0 { return drop_packet(); }
    if u16::from_be_bytes([packet[6], packet[7]]) & 0x3fff != 0 { return drop_packet(); }
    let source: [u8;4] = packet[12..16].try_into().unwrap();
    let destination: [u8;4] = packet[16..20].try_into().unwrap();
    let interface = STATE.lock().interface;
    if destination != interface.address && destination != [255,255,255,255] { return; }
    match packet[9] {
        PROTO_UDP => ingest_udp(source, &packet[ihl..total]),
        PROTO_ICMP => ingest_icmp(source, destination, &packet[ihl..total]),
        _ => {}
    }
}

fn ingest_udp(source: [u8;4], packet: &[u8]) {
    if packet.len() < UDP_HEADER { return drop_packet(); }
    let source_port = u16::from_be_bytes([packet[0],packet[1]]);
    let destination_port = u16::from_be_bytes([packet[2],packet[3]]);
    let length = u16::from_be_bytes([packet[4],packet[5]]) as usize;
    if length < UDP_HEADER || length > packet.len() { return drop_packet(); }
    let _ = deliver_udp(source, source_port, destination_port, &packet[UDP_HEADER..length]);
}

fn ingest_icmp(source: [u8;4], destination: [u8;4], packet: &[u8]) {
    if packet.len() < 8 || packet[0] != 8 || packet[1] != 0 || internet_checksum(packet) != 0 { return; }
    let interface = STATE.lock().interface;
    if destination != interface.address { return; }
    let mut icmp = packet.to_vec();
    icmp[0] = 0;
    icmp[2] = 0; icmp[3] = 0;
    let sum = internet_checksum(&icmp);
    icmp[2..4].copy_from_slice(&sum.to_be_bytes());
    let _ = send_ipv4_raw(source, PROTO_ICMP, &icmp);
}

fn send_ipv4_raw(destination: [u8;4], protocol: u8, payload: &[u8]) -> Result<(), NetError> {
    let (interface, mac, id) = {
        let mut state = STATE.lock();
        let interface = state.interface;
        let next_hop = if same_subnet(interface.address,destination,interface.netmask) { destination } else { interface.gateway };
        let mac = state.arp.get(&ip_u32(next_hop)).copied().ok_or(NetError::ResolutionPending)?;
        let id = state.ipv4_id; state.ipv4_id = state.ipv4_id.wrapping_add(1).max(1);
        (interface,mac,id)
    };
    if payload.len() + IPV4_HEADER > 1500 { return Err(NetError::PacketTooLarge); }
    let mut frame = vec![0u8; ETHERNET_HEADER + IPV4_HEADER + payload.len()];
    frame[..6].copy_from_slice(&mac); frame[6..12].copy_from_slice(&interface.mac);
    frame[12..14].copy_from_slice(&TYPE_IPV4.to_be_bytes());
    let ip=&mut frame[14..]; ip[0]=0x45; ip[2..4].copy_from_slice(&((IPV4_HEADER+payload.len()) as u16).to_be_bytes());
    ip[4..6].copy_from_slice(&id.to_be_bytes()); ip[6..8].copy_from_slice(&0x4000u16.to_be_bytes()); ip[8]=64; ip[9]=protocol;
    ip[12..16].copy_from_slice(&interface.address); ip[16..20].copy_from_slice(&destination);
    let sum=internet_checksum(&ip[..20]); ip[10..12].copy_from_slice(&sum.to_be_bytes()); ip[20..].copy_from_slice(payload);
    crate::driver::virtio_net::transmit(&frame).map_err(|_| NetError::LinkFailure)
}

fn drop_packet() {
    let mut state=STATE.lock();
    state.dropped_packets=state.dropped_packets.saturating_add(1);
}

fn internet_checksum(bytes: &[u8]) -> u16 {
    let mut sum=0u32; let mut chunks=bytes.chunks_exact(2);
    for pair in &mut chunks { sum=sum.wrapping_add(u16::from_be_bytes([pair[0],pair[1]]) as u32); }
    if let Some(last)=chunks.remainder().first() { sum=sum.wrapping_add((*last as u32)<<8); }
    while sum>>16 != 0 { sum=(sum&0xffff)+(sum>>16); }
    !(sum as u16)
}

pub fn poll_device() {
    crate::driver::virtio_net::poll_receive();
}

#[cfg(feature = "boot-tests")]
pub fn self_test() -> Result<(), &'static str> {
    let p1=PrincipalId::new(0x1111).ok_or("net test principal")?;
    let p2=PrincipalId::new(0x2222).ok_or("net test principal")?;
    bind(p1,40000).map_err(|_|"net bind")?;
    bind(p2,40001).map_err(|_|"net bind")?;
    send_udp(p1,40000,[127,0,0,1],40001,b"emuru-loopback").map_err(|_|"net loopback send")?;
    let packet=recv_udp(p2,40001).map_err(|_|"net loopback receive")?;
    if packet.source_port!=40000 || packet.payload.as_slice()!=b"emuru-loopback" { return Err("net loopback payload"); }
    unbind(p1,40000).map_err(|_|"net unbind")?; unbind(p2,40001).map_err(|_|"net unbind")?;
    Ok(())
}
