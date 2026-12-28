//! WebRTC SDP ICE-candidate rewriter and viewer-side loopback UDP bridge.
//!
//! Lets any browser connect to a remote embedded TailRemote host over Cranibox's
//! authenticated iroh P2P / relay tunnel without Tailscale or open firewall ports:
//! 1. Remote TailRemote answers `POST /api/offer` with host candidate `<ip> <remote_port>`.
//! 2. Viewer opens a local loopback UDP socket (`127.0.0.1:<local_port>`) backed by
//!    the authenticated `desktop/udp?port=<remote_port>` tunnel.
//! 3. Viewer rewrites the SDP Answer candidates to `127.0.0.1 <local_port>` so the
//!    browser's STUN / DTLS / SRTP / SCTP datagrams flow seamlessly through iroh.
use agent_workspace_runtime::peers::desktop::{Event, MAX_CHUNK, Stream};
use anyhow::{Context, Result};
use std::net::{Ipv4Addr, SocketAddr};
use tokio::net::UdpSocket;
use tokio_util::sync::CancellationToken;

/// Extract the first host UDP candidate port from a TailRTC SDP Answer.
pub fn extract_host_udp_port(sdp: &str) -> Option<u16> {
    for line in sdp.lines() {
        let trimmed = line.trim();
        let Some(rest) = trimmed.strip_prefix("a=candidate:") else {
            continue;
        };
        // Format: <foundation> <component> <proto> <priority> <ip> <port> typ <type> ...
        let parts: Vec<&str> = rest.split_whitespace().collect();
        if parts.len() >= 8
            && parts[2].eq_ignore_ascii_case("udp")
            && parts[6].eq_ignore_ascii_case("typ")
            && parts[7].eq_ignore_ascii_case("host")
            && let Ok(port) = parts[5].parse::<u16>()
            && port > 0
        {
            return Some(port);
        }
    }
    None
}

/// Rewrite TailRTC SDP Answer host candidates (and matching `c=` / `m=` lines) from
/// `<any_ip>:<remote_port>` to `127.0.0.1:<local_port>`, preserving CRLF line endings.
pub fn rewrite_sdp_candidate(sdp: &str, remote_port: u16, local_port: u16) -> String {
    let remote_str = remote_port.to_string();
    let local_str = local_port.to_string();
    let crlf = sdp.contains("\r\n");
    let ending = if crlf { "\r\n" } else { "\n" };

    let mut out = String::with_capacity(sdp.len() + 32);
    for raw_line in sdp.split('\n') {
        let line = raw_line.trim_end_matches('\r');
        if line.is_empty() && raw_line.is_empty() {
            continue;
        }
        if let Some(rest) = line.strip_prefix("a=candidate:") {
            let mut parts: Vec<&str> = rest.split_whitespace().collect();
            if parts.len() >= 8
                && parts[2].eq_ignore_ascii_case("udp")
                && parts[5] == remote_str
                && parts[6].eq_ignore_ascii_case("typ")
                && parts[7].eq_ignore_ascii_case("host")
            {
                parts[4] = "127.0.0.1";
                parts[5] = &local_str;
                out.push_str("a=candidate:");
                out.push_str(&parts.join(" "));
                out.push_str(ending);
                continue;
            }
        } else if line.starts_with("c=IN IP4 ") {
            out.push_str("c=IN IP4 127.0.0.1");
            out.push_str(ending);
            continue;
        } else if line.starts_with("m=") {
            let mut parts: Vec<&str> = line.split_whitespace().collect();
            if parts.len() >= 2 && parts[1] == remote_str {
                parts[1] = &local_str;
                out.push_str(&parts.join(" "));
                out.push_str(ending);
                continue;
            }
        }
        out.push_str(line);
        out.push_str(ending);
    }
    out
}

/// Bind an ephemeral loopback UDP socket on the viewer machine and pump datagrams
/// bidirectionally over `stream` until `cancel` triggers or `stream` closes.
pub async fn spawn_viewer_udp_bridge(mut stream: Stream, cancel: CancellationToken) -> Result<u16> {
    let socket = UdpSocket::bind(SocketAddr::from((Ipv4Addr::LOCALHOST, 0)))
        .await
        .context("bind viewer loopback UDP bridge socket")?;
    let local_port = socket.local_addr()?.port();
    tokio::spawn(async move {
        let mut buf = vec![0u8; MAX_CHUNK];
        let mut browser_peer: Option<SocketAddr> = None;
        // ICE consent checks continue even on a static desktop.
        let mut last_browser_packet = tokio::time::Instant::now();
        let mut check = tokio::time::interval(std::time::Duration::from_secs(10));
        loop {
            tokio::select! {
                _ = cancel.cancelled() => break,
                _ = check.tick() => if last_browser_packet.elapsed().as_secs() >= 45 { break; },
                recv = socket.recv_from(&mut buf) => {
                    let Ok((count, src)) = recv else { break; };
                    if count == 0 || !src.ip().is_loopback() {
                        continue;
                    }
                    last_browser_packet = tokio::time::Instant::now();
                    browser_peer = Some(src);
                    if stream.send(buf[..count].to_vec()).is_err() {
                        // Drop on transient queue full; break only when closed.
                        if stream.output.is_closed() {
                            break;
                        }
                    }
                }
                event = stream.output.recv() => match event {
                    Some(Event::Data(data)) => {
                        if let Some(peer) = browser_peer {
                            let _ = socket.send_to(&data, peer).await;
                        }
                    }
                    _ => break,
                },
            }
        }
        cancel.cancel();
        drop(stream);
    });
    Ok(local_port)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::Arc;
    use tokio::sync::Semaphore;

    #[test]
    fn extracts_and_rewrites_tailrtc_host_candidates() {
        let sdp = concat!(
            "v=0\r\n",
            "o=- 12345 2 IN IP4 127.0.0.1\r\n",
            "s=-\r\n",
            "t=0 0\r\n",
            "m=video 51234 UDP/TLS/RTP/SAVPF 96\r\n",
            "c=IN IP4 100.64.1.2\r\n",
            "a=candidate:1 1 udp 2130706431 100.64.1.2 51234 typ host\r\n",
            "a=end-of-candidates\r\n"
        );
        assert_eq!(extract_host_udp_port(sdp), Some(51234));
        let rewritten = rewrite_sdp_candidate(sdp, 51234, 60001);
        assert!(rewritten.contains("m=video 60001 UDP/TLS/RTP/SAVPF 96\r\n"));
        assert!(rewritten.contains("c=IN IP4 127.0.0.1\r\n"));
        assert!(rewritten.contains("a=candidate:1 1 udp 2130706431 127.0.0.1 60001 typ host\r\n"));
        assert!(!rewritten.contains("51234"));
        assert!(!rewritten.contains("100.64.1.2"));
    }

    #[tokio::test]
    async fn viewer_and_host_udp_bridge_round_trips_datagrams() {
        // Simulate a TailRTC UDP server socket on the host.
        let host_rtc_sock = UdpSocket::bind(SocketAddr::from((Ipv4Addr::LOCALHOST, 0)))
            .await
            .unwrap();
        let host_rtc_port = host_rtc_sock.local_addr().unwrap().port();

        // Host-side tunnel endpoint connected to TailRTC's UDP socket.
        let host_bridge_sock = UdpSocket::bind(SocketAddr::from((Ipv4Addr::LOCALHOST, 0)))
            .await
            .unwrap();
        host_bridge_sock
            .connect(SocketAddr::from((Ipv4Addr::LOCALHOST, host_rtc_port)))
            .await
            .unwrap();

        let permit = Arc::new(Semaphore::new(1)).try_acquire_owned().unwrap();
        let stream = Stream::from_udp(host_bridge_sock, permit, || true);

        // Viewer-side loopback UDP bridge.
        let cancel = CancellationToken::new();
        let viewer_port = spawn_viewer_udp_bridge(stream, cancel.clone())
            .await
            .unwrap();

        // Simulate a browser WebRTC UDP socket talking to `127.0.0.1:viewer_port`.
        let browser_sock = UdpSocket::bind(SocketAddr::from((Ipv4Addr::LOCALHOST, 0)))
            .await
            .unwrap();
        browser_sock
            .send_to(
                b"STUN-BINDING-REQ",
                SocketAddr::from((Ipv4Addr::LOCALHOST, viewer_port)),
            )
            .await
            .unwrap();

        // Host TailRTC receives the exact datagram and replies.
        let mut buf = [0u8; 64];
        let (n, from) = host_rtc_sock.recv_from(&mut buf).await.unwrap();
        assert_eq!(&buf[..n], b"STUN-BINDING-REQ");
        host_rtc_sock
            .send_to(b"STUN-BINDING-RESP", from)
            .await
            .unwrap();

        // Browser receives the exact reply datagram!
        let (n2, _) = browser_sock.recv_from(&mut buf).await.unwrap();
        assert_eq!(&buf[..n2], b"STUN-BINDING-RESP");

        cancel.cancel();
    }
}
