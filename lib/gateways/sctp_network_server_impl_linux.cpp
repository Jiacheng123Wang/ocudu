// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI

/// \brief Linux-only parts of the SCTP server: per-association socket handling.
///
/// Moved verbatim from sctp_network_server_impl.cpp (upstream SRS code, Linux
/// peel-off backend): sctp_associaton_context::receive() and
/// subscribe_association_to_broker() are only compiled on Linux, where each
/// association owns a peeled-off fd registered with the io_broker. macOS
/// (usrsctp, one-to-many parent socket) never references these members.
///
/// On Linux each association gets a peeled-off fd subscribed to the broker, so
/// the receive path is per-association. On macOS the single one-to-many socket
/// delivers every association through the parent-socket receive() path, so
/// these members are declared but never referenced there.

#include "sctp_dtls_ssl.h"
#include "sctp_network_server_impl.h"
#include "ocudu/gateways/sctp_socket.h"
#include "ocudu/ocudulog/ocudulog.h"
#include <array>
#include <netinet/sctp.h>

using namespace ocudu;

void sctp_network_server_impl::sctp_associaton_context::receive()
{
  if (parent.node_cfg.dtls_cfg.has_value()) {
    receive_dtls();
  } else {
    receive_plain();
  }
}

void sctp_network_server_impl::sctp_associaton_context::receive_plain()
{
  struct sctp_sndrcvinfo                                                                      sri       = {};
  int                                                                                         msg_flags = 0;
  alignas(alignof(union sctp_notification)) std::array<uint8_t, network_gateway_sctp_max_len> temp_recv_buffer;

  // fromlen is an in/out variable in sctp_recvmsg.
  sockaddr_storage msg_src_addr;
  socklen_t        msg_src_addrlen = sizeof(msg_src_addr);

  int rx_bytes = ::sctp_recvmsg(fd,
                                temp_recv_buffer.data(),
                                temp_recv_buffer.size(),
                                (struct sockaddr*)&msg_src_addr,
                                &msg_src_addrlen,
                                &sri,
                                &msg_flags);

  if (rx_bytes == -1) {
    if (errno != EAGAIN) {
      parent.logger.error("Error reading from SCTP socket: {}", ::strerror(errno));
      while (not parent.app_exec.defer([this, keepalive = parent.keepalive_token]() {
        if (*keepalive) {
          parent.handle_sctp_comm_lost(assoc_id);
        }
      })) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    } else {
      if (!parent.node_cfg.non_blocking_mode) {
        parent.logger.debug("Socket timeout reached");
      }
    }
    return;
  }

  /// We pass the actual data and association handling back to the parent, to avoid code duplication.
  auto payload = std::vector<uint8_t>(temp_recv_buffer.begin(), temp_recv_buffer.begin() + rx_bytes);
  parent.receive_impl(std::move(payload), sri, msg_flags, msg_src_addr, msg_src_addrlen);
}

void sctp_network_server_impl::sctp_associaton_context::receive_dtls()
{
  ocudu_assert(parent.node_cfg.dtls_cfg.has_value(), "Receive DTLS called, but no DTLS config provided");

  if (ssl == nullptr) {
    return;
  }
  if (not ssl->is_init_finished()) {
    if (ssl->handshake()) {
      while (not parent.app_exec.defer([this, keepalive = parent.keepalive_token]() {
        if (*keepalive) {
          parent.mark_connection_as_complete(addr);
        }
      })) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    }
    return;
  }

  expected<byte_buffer, dtls_ssl_read_error> plain = ssl->receive();
  if (not plain.has_value()) {
    dtls_ssl_read_error err = plain.error();
    if (err == dtls_ssl_read_error::shutdown) {
      parent.logger.debug("Got read error due to DTLS shutdown. Attempting plain read to handle notifications.");
      receive_plain();
    } else if (err == dtls_ssl_read_error::not_connected) {
      parent.logger.debug("Got read error due to connection already terminated.");
    } else {
      parent.logger.error("Got read error in DTLS read");
    }
    return;
  }

  auto payload_holder = std::make_shared<byte_buffer>(std::move(*plain));
  if (plain.has_value()) {
    while (not parent.app_exec.defer([this, keepalive = parent.keepalive_token, payload_holder]() mutable {
      if (*keepalive) {
        sctp_data_recv_notifier->on_new_sdu(std::move(*payload_holder));
      }
    })) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
}

bool sctp_network_server_impl::subscribe_association_to_broker(unique_fd assoc_fd, sctp_associaton_context& assoc_ctxt)
{
  assoc_ctxt.io_sub = broker.register_fd(
      std::move(assoc_fd),
      io_rx_executor,
      [&assoc_ctxt]() { assoc_ctxt.receive(); },
      [this, assoc_id = assoc_ctxt.assoc_id](io_broker::error_code code) {
        // An IO error on an association, e.g. after the peer aborted it, only ends that association. The listener
        // and the other associations stay.
        logger.info("{} assoc={}: Connection loss due to IO error code={}", node_cfg.if_name, assoc_id, (int)code);
        while (not app_exec.defer([this, keepalive = keepalive_token, assoc_id]() {
          // The association may already be gone, e.g. after an SCTP_COMM_LOST notification.
          if (*keepalive and associations.count(assoc_id) != 0) {
            handle_sctp_comm_lost(assoc_id);
          }
        })) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      });
  return assoc_ctxt.io_sub.registered();
}
