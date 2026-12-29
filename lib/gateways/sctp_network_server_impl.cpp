// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI

#include "sctp_network_server_impl.h"
#include "sctp_dtls.h"
#include "sctp_dtls_ssl.h"
#include "sctp_socket_backend.h"
#include "ocudu/gateways/sctp_socket.h"
#include "ocudu/ocudulog/ocudulog.h"
#include "ocudu/support/synchronization/sync_event.h"

using namespace ocudu;

/// Stream number to use for sending.
static constexpr unsigned stream_no = 0;

sctp_network_server_impl::sctp_associaton_context::sctp_associaton_context(int                       assoc_id_,
                                                                           int                       fd_,
                                                                           sctp_network_server_impl& parent_) :
  assoc_id(assoc_id_), fd(fd_), parent(parent_)
{
}

class sctp_network_server_impl::sctp_send_notifier : public sctp_association_sdu_notifier
{
public:
  sctp_send_notifier(sctp_network_server_impl&                                parent,
                     const sctp_network_server_impl::sctp_associaton_context& assoc_,
                     ocudulog::basic_logger&                                  logger_) :
    ppid(parent.node_cfg.ppid),
    fd(assoc_.fd),
    if_name(parent.node_cfg.if_name),
    assoc_id(assoc_.assoc_id),
    assoc(assoc_),
    client_addr(assoc.addr),
    ssl_enabled(parent.node_cfg.dtls_cfg.has_value()),
    assoc_shutdown_flag(assoc.association_shutdown_received),
    logger(logger_)
  {
  }

  ~sctp_send_notifier() override { close(SCTP_EOF); }

  bool on_new_sdu(byte_buffer sdu) override
  {
    if (assoc_shutdown_flag->load(std::memory_order_relaxed)) {
      // It has already been released.
      return false;
    }
    // A PDU that DTLS cannot write would close the association, so it is refused here.
    const uint32_t max_len = ssl_enabled ? dtls_ssl::dtls_max_len : network_gateway_sctp_max_len;
    if (sdu.length() > max_len) {
      logger.error("{}: PDU of {} bytes exceeds maximum length of {} bytes", if_name, sdu.length(), max_len);
      return false;
    }
    logger.debug("{} assoc={}: Sending PDU of {} bytes", if_name, assoc_id, sdu.length());

    span<const uint8_t> pdu_span = to_span(sdu, send_buffer);

    transport_layer_address::native_type dest_addr  = client_addr.native();
    int                                  bytes_sent = -1;
    if (not ssl_enabled) {
      bytes_sent = ::sctp_sendmsg(
          fd, pdu_span.data(), pdu_span.size(), dest_addr.addr, dest_addr.addrlen, htonl(ppid), 0, stream_no, 0, 0);
      if (bytes_sent <= 0) {
        logger.error("{} assoc={}: Closing SCTP association. Cause: Couldn't send {} B of data. errno={}",
                     if_name,
                     assoc_id,
                     pdu_span.size_bytes(),
                     ::strerror(errno));
      }
    } else {
      bytes_sent = assoc.ssl->write(pdu_span);
    }

    if (bytes_sent <= 0) {
      close(SCTP_EOF);
      return false;
    }

    return true;
  }

  void abort_association() override { close(SCTP_ABORT); }

private:
  /// \brief Closes the association, with a graceful shutdown (SCTP_EOF) or an abort (SCTP_ABORT).
  ///
  /// With an abort, the association ends at once and the server gets SCTP_COMM_LOST, even if the client does not
  /// respond. A graceful shutdown ends only when the client completes it, or when the SCTP retransmissions give up.
  void close(uint16_t snd_flags)
  {
    if (assoc_shutdown_flag->load(std::memory_order_relaxed)) {
      // Already closed.
      return;
    }

    const char* close_type = snd_flags == SCTP_ABORT ? "ABORT" : "EOF";

    // Send EOF or ABORT to SCTP client (platform mechanism in the backend: sendmsg + SCTP_SNDINFO control message
    // on Linux, sctp_sendmsg with the flag through the usrsctp shim on macOS).
    transport_layer_address::native_type dest_addr  = client_addr.native();
    int                                  bytes_sent = sctp_backend::send_eof(
        fd, dest_addr.addr, dest_addr.addrlen, htonl(ppid), stream_no, snd_flags);

    if (bytes_sent == -1) {
      // Failed to send EOF or ABORT.
      // Note: It may happen when the sender notifier is removed just before the SCTP shutdown event is handled in
      // the server recv thread.
      logger.info("{} assoc={}: Couldn't send {} during shut down (errno=\"{}\")",
                  if_name,
                  assoc_id,
                  close_type,
                  ::strerror(errno));
    } else {
      logger.debug("{} assoc={}: Sent {} to SCTP client and closed SCTP association", if_name, assoc_id, close_type);
    }

    // Signal sender closed the channel.
    assoc_shutdown_flag->store(true, std::memory_order_relaxed);
  }

  const uint32_t                                           ppid;
  const int                                                fd;
  std::string                                              if_name;
  const int                                                assoc_id;
  const sctp_network_server_impl::sctp_associaton_context& assoc;
  const transport_layer_address                            client_addr;
  bool                                                     ssl_enabled;
  // This flag is shared by the server main class and this notifier and is used to signal the association shut down.
  // Note: shared_ptr copy used to avoid the case when the notifier outlives the association.
  std::shared_ptr<std::atomic<bool>> assoc_shutdown_flag;
  ocudulog::basic_logger&            logger;

  // Buffer used to store data to send to client.
  std::array<uint8_t, network_gateway_sctp_max_len> send_buffer;
};

sctp_network_server_impl::sctp_network_server_impl(const ocudu::sctp_network_gateway_config& sctp_cfg_,
                                                   io_broker&                                broker_,
                                                   task_executor&                            io_rx_executor_,
                                                   task_executor&                            app_exec_,
                                                   sctp_network_association_factory&         assoc_factory_) :
  sctp_network_gateway_common_impl(sctp_cfg_),
  broker(broker_),
  io_rx_executor(io_rx_executor_),
  app_exec(app_exec_),
  assoc_factory(assoc_factory_),
  keepalive_token(std::make_shared<bool>(true))
{
}

sctp_network_server_impl::~sctp_network_server_impl()
{
  if (*keepalive_token) {
    logger.error("{}: stop() must be called before destroying the SCTP server", node_cfg.if_name);
    report_error("{}: stop() must be called before destroying the SCTP server", node_cfg.if_name);
  }
}

void sctp_network_server_impl::stop()
{
  sync_event ev;
  defer_socket_shutdown(nullptr, ev.get_token());
  ev.wait();
}

bool sctp_network_server_impl::create_and_bind()
{
  if (not this->create_and_bind_common(SOCK_SEQPACKET)) {
    return false;
  }
  if (OCUDU_DTLS_SCTP_SUPPORT and node_cfg.dtls_cfg.has_value()) {
    dtls_ctxt = create_dtls_context(*node_cfg.dtls_cfg);
    if (not dtls_ctxt->init(socket.fd().value())) {
      report_error("Could not initialize DTLS context in SCTP gateway. if={}", node_cfg.if_name);
    }
    logger.debug("Created DTLS context. if={} cert={}", node_cfg.if_name, node_cfg.dtls_cfg->cert_filename);
  }
  return true;
}

void sctp_network_server_impl::receive()
{
  // Platform mapping lives in the backend: exactly one message per wake-up on Linux (the peeled-off association
  // fds deliver one event per notification), read + drain on macOS (several messages can queue behind the single
  // bridge wake-up byte).
  const auto sink = [](void*                         user,
                       std::vector<uint8_t>          payload,
                       const struct sctp_sndrcvinfo& sri,
                       int                           msg_flags,
                       const sockaddr_storage&       src_addr,
                       socklen_t                     src_addrlen) {
    static_cast<sctp_network_server_impl*>(user)->receive_impl(
        std::move(payload), sri, msg_flags, src_addr, src_addrlen);
  };
  const int ret = sctp_backend::receive_available(socket.fd().value(), sink, this);

  // Handle error.
  if (ret < 0) {
    if (errno != EAGAIN) {
      logger.error("Error reading from SCTP socket: {}", ::strerror(errno));
      defer_socket_shutdown(nullptr);
    } else {
      if (!node_cfg.non_blocking_mode) {
        logger.debug("Socket timeout reached");
      }
    }
  }
}

void sctp_network_server_impl::receive_impl(std::vector<uint8_t>      payload,
                                            struct sctp_sndrcvinfo    sri,
                                            int                       msg_flags,
                                            sockaddr_storage          msg_src_addr,
                                            socklen_t                 msg_src_addrlen)
{
  // The task is rebuilt on every retry, so the payload must survive a failed dispatch: hold it behind a shared_ptr
  // instead of moving it into the lambda. Costs one small allocation and never copies the payload bytes.
  auto payload_holder = std::make_shared<const std::vector<uint8_t>>(std::move(payload));
  while (not app_exec.defer(
      [this, keepalive = keepalive_token, payload = payload_holder, msg_flags, sri, msg_src_addr, msg_src_addrlen]() {
        if (!*keepalive) {
          return;
        }
        if (msg_flags & MSG_NOTIFICATION) {
          handle_notification(
              *payload, sri.sinfo_assoc_id, reinterpret_cast<const sockaddr&>(msg_src_addr), msg_src_addrlen);
        } else {
          handle_data(sri.sinfo_assoc_id, *payload);
        }
      })) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

void sctp_network_server_impl::handle_socket_shutdown(const char* cause)
{
  // Stop handling new SCTP events FIRST: the broker deregistration only completes once every in-flight receive
  // callback has finished, so the association map cannot be mutated by the io path while it is swept below. The
  // sweep used to run before this reset, which raced with concurrent association removals from the io path when
  // app_exec is a non-serial executor (e.g. the inline executor used by the gateway unit tests) and crashed
  // sporadically in the multi-client teardown.
  io_sub.reset();

  // Clean up all associations.
  while (not associations.empty()) {
    // TO-DO: send EOF to close association gracefully
    handle_association_shutdown(associations.begin()->first, cause);
    remove_association(associations.begin()->first);
  }
}

void sctp_network_server_impl::defer_socket_shutdown(const char* cause, const std::optional<scoped_sync_token>& token)
{
  // Capture the token by copy rather than by move: defer() consumes the task on failure, so a moved token would be
  // gone on the next retry. scoped_sync_token is reference counted, so each attempt just bumps the count.
  while (not app_exec.defer([this, keepalive = keepalive_token, token]() {
    if (*keepalive) {
      *keepalive = false;
      handle_socket_shutdown(nullptr);
    }
  })) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

void sctp_network_server_impl::handle_data(int assoc_id, span<const uint8_t> payload)
{
  auto assoc_it = associations.find(assoc_id);
  if (assoc_it == associations.end()) {
    logger.error("{} assoc={}: Received data on unknown SCTP association", node_cfg.if_name, assoc_id);
    return;
  }

  logger.debug("{} assoc={}: Received {} bytes", node_cfg.if_name, assoc_id, payload.size());

  // Note: For SCTP, we avoid byte buffer allocation failures by resorting to fallback allocation.
  assoc_it->second.sctp_data_recv_notifier->on_new_sdu(byte_buffer{byte_buffer::fallback_allocation_tag{}, payload});
}

async_task<bool> sctp_network_server_impl::connect(std::vector<transport_layer_address> dest_addrs)
{
  return launch_async([this,
                       dest_addrs            = std::move(dest_addrs),
                       pending_it            = pending_connects.end(),
                       sctp_connectx_success = false,
                       result                = false](coro_context<async_task<bool>>& ctx) mutable {
    CORO_BEGIN(ctx);

    if (dest_addrs.empty()) {
      logger.error("{}: Cannot initiate SCTP connection with empty destination address list", node_cfg.if_name);
      CORO_EARLY_RETURN(false);
    }

    // fmt::format of fmt::join view is required before passing to the logger, otherwise TSAN may report
    // use-after-free.
    logger.info(
        "{}: Initiating SCTP connection to [{}]", node_cfg.if_name, fmt::format("{}", fmt::join(dest_addrs, ", ")));

    // Reject if any of the requested addresses already has a pending connect in flight.
    for (const auto& dest_addr : dest_addrs) {
      if (std::any_of(pending_connects.begin(), pending_connects.end(), [&dest_addr](const pending_connect& pending) {
            return pending.contains(dest_addr);
          })) {
        logger.warning("{}: Connection overlapping with {} already in progress, rejecting duplicate connect",
                       node_cfg.if_name,
                       dest_addr);
        CORO_EARLY_RETURN(false);
      }
    }

    // Insert pending connect entry with default constructed manual_event, so the SCTP_COMM_UP / SCTP_CANT_STR_ASSOC
    // handlers can find it as soon as sctp_connectx() returns.
    pending_it             = pending_connects.emplace(pending_connects.end());
    pending_it->dest_addrs = dest_addrs;

    {
      // Pack addresses into a contiguous buffer using each address's actual sockaddr size (sockaddr_in vs
      // sockaddr_in6), as required by sctp_connectx().
      std::vector<uint8_t> packed_addrs;
      size_t               total_size = 0;
      for (const auto& addr : dest_addrs) {
        total_size += addr.native().addrlen;
      }
      packed_addrs.resize(total_size);
      size_t offset = 0;
      for (const auto& addr : dest_addrs) {
        transport_layer_address::native_type native_addr = addr.native();
        std::memcpy(packed_addrs.data() + offset, native_addr.addr, native_addr.addrlen);
        offset += native_addr.addrlen;
      }

      int ret = ::sctp_connectx(get_socket_fd(),
                                reinterpret_cast<sockaddr*>(packed_addrs.data()),
                                static_cast<int>(dest_addrs.size()),
                                nullptr);
      if (ret == -1 && errno != EINPROGRESS) {
        // fmt::format of fmt::join view is required, otherwise TSAN may report use-after-free.
        logger.error("{}: sctp_connectx to [{}] failed. errno={}",
                     node_cfg.if_name,
                     fmt::format("{}", fmt::join(dest_addrs, ", ")),
                     ::strerror(errno));
      } else {
        sctp_connectx_success = true;
      }
    }

    if (not sctp_connectx_success) {
      // Clean up the event from pending_connects on sctp_connectx() immediate failure.
      pending_connects.erase(pending_it);
      CORO_EARLY_RETURN(false);
    }

    // Wait for SCTP_COMM_UP or SCTP_CANT_STR_ASSOC.
    CORO_AWAIT_VALUE(result, pending_it->event);

    // Clean up the event from pending_connects after awaited SCTP notification received.
    pending_connects.erase(pending_it);

    CORO_RETURN(result);
  });
}

void sctp_network_server_impl::handle_notification(span<const uint8_t> payload,
                                                   sctp_assoc_t        assoc,
                                                   const sockaddr&     src_addr,
                                                   socklen_t           src_addr_len)
{
  if (not validate_and_log_sctp_notification(payload)) {
    // Handle error.
    handle_association_shutdown(assoc, "The received message is invalid");
    return;
  }
  const auto* notif = reinterpret_cast<const union sctp_notification*>(payload.data());

  switch (notif->sn_header.sn_type) {
    case SCTP_ASSOC_CHANGE: {
      const struct sctp_assoc_change* n = &notif->sn_assoc_change;
      switch (n->sac_state) {
        case SCTP_COMM_UP:
          handle_sctp_comm_up(*n, src_addr, src_addr_len);
          break;
        case SCTP_COMM_LOST:
          handle_sctp_comm_lost(n->sac_assoc_id);
          break;
        case SCTP_CANT_STR_ASSOC:
          handle_cannot_start_association(n->sac_assoc_id, src_addr, src_addr_len);
          break;
        case SCTP_SHUTDOWN_COMP:
          handle_sctp_shutdown_comp(n->sac_assoc_id);
          break;
        default:
          break;
      }
      break;
    }
    case SCTP_SHUTDOWN_EVENT: {
      const struct sctp_shutdown_event* n = &notif->sn_shutdown_event;
      handle_association_shutdown(n->sse_assoc_id, "Client requested the shutdown");
      break;
    }
    default:
      break;
  }
}

void sctp_network_server_impl::handle_dtls_notification(const union sctp_notification* notif, int assoc_id)
{
  logger.debug("{} assoc={}: received SCTP notification from DTLS association. type={}",
               node_cfg.if_name,
               assoc_id,
               static_cast<sctp_sn_type>(notif->sn_header.sn_type));

  if (notif->sn_header.sn_length > sizeof(sctp_notification)) {
    logger.error("{} assoc={}: received SCTP notification with larger length then allowed. type={} len={}",
                 node_cfg.if_name,
                 assoc_id,
                 static_cast<sctp_sn_type>(notif->sn_header.sn_type),
                 notif->sn_header.sn_length);
    return;
  }

  // Copy notification from DTLS buffers to our own.
  std::vector<uint8_t> payload;
  payload.resize(notif->sn_header.sn_length);
  memcpy(payload.data(), notif, payload.size());

  // The task is rebuilt on every retry, so the payload must survive a failed dispatch: hold it behind a shared_ptr
  // instead of moving it into the lambda. Costs one small allocation and never copies the payload bytes.
  auto payload_holder = std::make_shared<const std::vector<uint8_t>>(std::move(payload));

  while (not app_exec.defer([this, assoc_id, payload_holder, keepalive = keepalive_token]() {
    if (not *keepalive) {
      return;
    }
    auto it = associations.find(assoc_id);
    if (it == associations.end()) {
      logger.warning("{} assoc={}: not handling DTLS notification. Cause: Association does not exist.",
                     node_cfg.if_name,
                     assoc_id);
      return;
    }
    handle_notification(*payload_holder, assoc_id, *it->second.addr.native().addr, it->second.addr.native().addrlen);
  })) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

void sctp_network_server_impl::handle_sctp_comm_up(const struct sctp_assoc_change& assoc_change,
                                                   const sockaddr&                 src_addr,
                                                   socklen_t                       src_addr_len)
{
  int  assoc_id = assoc_change.sac_assoc_id;
  auto it       = associations.find(assoc_id);
  if (it != associations.end()) {
    logger.warning("{} assoc={}: SCTP COMM UP received but association already existed", node_cfg.if_name, assoc_id);
    return;
  }

  // Platform mapping lives in the backend: on Linux a per-association socket is peeled off (needed for DTLS and
  // per-association broker subscription); on macOS the single one-to-many socket delivers every association and
  // nothing is peeled off.
  auto peeled = sctp_backend::peel_off_socket(socket.fd().value(), assoc_id);
  if (peeled.supported and not peeled.fd.is_open()) {
    logger.error(
        "{} assoc={}: Could not peel off new association. err={}", node_cfg.if_name, assoc_id, ::strerror(errno));
    /// Remove association as if it was lost. Do it directly, as we are running in the app excutor already.
    handle_association_shutdown(assoc_id, "Peel-off error");
    remove_association(assoc_id);
    return;
  }

  /// Make sure peeled-off socket follows the blocking mode of the parent.
  if (peeled.supported and node_cfg.non_blocking_mode) {
    ::set_non_blocking(peeled.fd, logger);
  }

  // The association context send fd: the peeled-off fd on Linux, the parent one-to-many socket fd on macOS.
  const int ctx_fd = peeled.supported ? peeled.fd.value() : socket.fd().value();

  // Add an entry for the association in the lookup
  auto result = associations.emplace(std::piecewise_construct,
                                     std::forward_as_tuple(assoc_id),
                                     std::forward_as_tuple(assoc_id, ctx_fd, *this));
  if (not result.second) {
    logger.error("{} assoc={}: Unable to create new SCTP association", node_cfg.if_name, assoc_id);
    return;
  }

  // Fill the association context.
  sctp_associaton_context& assoc_ctxt      = result.first->second;
  assoc_ctxt.addr                          = transport_layer_address::create_from_sockaddr(src_addr, src_addr_len);
  assoc_ctxt.association_shutdown_received = std::make_shared<std::atomic<bool>>(false);
  assoc_ctxt.sctp_data_recv_notifier =
      assoc_factory.create(std::make_unique<sctp_send_notifier>(*this, assoc_ctxt, logger),
                           sctp_association_info{assoc_ctxt.assoc_id, assoc_ctxt.addr});
  if (assoc_ctxt.sctp_data_recv_notifier == nullptr) {
    // Log before the association is erased, as the erase destroys assoc_ctxt.
    logger.error("{} assoc={} client={}: Unable to create a new SCTP association handler",
                 node_cfg.if_name,
                 assoc_id,
                 assoc_ctxt.addr);
    associations.erase(assoc_id);
    return;
  }

  if (node_cfg.dtls_cfg.has_value()) {
    auto addr = assoc_ctxt.addr;
    addr.set_port(0); // Ignore port from peer.
    auto      mode_it = node_cfg.dtls_cfg->mode_map.find(addr);
    dtls_mode mode    = (mode_it != node_cfg.dtls_cfg->mode_map.end()) ? mode_it->second : node_cfg.dtls_cfg->mode;
    assoc_ctxt.ssl    = create_dtls_ssl(dtls_ssl_config{mode, static_cast<sctp_assoc_t>(assoc_ctxt.assoc_id)}, {*dtls_ctxt, *this});
    if (not assoc_ctxt.ssl->init(assoc_ctxt.fd)) {
      logger.error("{} assoc={}: Could not initialize DTLS context for new association", node_cfg.if_name, assoc_id);
      /// Remove association as if it was lost. Do it directly, as we are running in the app executor already.
      handle_association_shutdown(assoc_id, "DTLS error");
      remove_association(assoc_id);
      return;
    }
  }

  logger.info("{} assoc={}: New client SCTP association (client_addr={})", node_cfg.if_name, assoc_id, assoc_ctxt.addr);

  // If this was a pending outgoing connection, defer to enqueue the success signal so that any tasks enqueued by
  // the assoc_factory.create() callback can run before the awaiting coroutine resumes. Signaling inline here would
  // resume the coroutine within this task, before the enqueued tasks that connect the notifiers have a chance to
  // finish. unique_fd is move-only and defer() consumes the task on failure, so moving the fd into the lambda would
  // close it on the first failed dispatch and leave later retries subscribing an already closed socket. Hold it
  // behind a shared_ptr so ownership survives until an attempt is actually enqueued.
  auto fd_holder = std::make_shared<unique_fd>(std::move(peeled.fd));
  while (not app_exec.defer([this, addr = assoc_ctxt.addr, fd_holder, assoc_id]() mutable {
    auto pending_it = std::find_if(pending_connects.begin(),
                                   pending_connects.end(),
                                   [&addr](const pending_connect& pending) { return pending.contains(addr); });

    /// If DTLS is not configured, mark connection as complete. Otherwise, wait for the DTLS handshake before
    /// signaling the connection is set up to upper layers.
    if (pending_it != pending_connects.end() && !node_cfg.dtls_cfg.has_value()) {
      pending_it->event.set(true);
    }
    // The association may have been removed before this task runs, so it is looked up again.
    auto assoc_it = associations.find(assoc_id);
    if (assoc_it == associations.end()) {
      logger.info(
          "{} assoc={}: Association removed before its registration in the IO broker", node_cfg.if_name, assoc_id);
      return;
    }
    /// Register peeled-off socket in IO broker (Linux only: there is no peeled-off fd on macOS).
    if (fd_holder->is_open() and not subscribe_association_to_broker(std::move(*fd_holder), assoc_it->second)) {
      logger.error("Connection loss due to IO broker subscription failure");
      handle_association_shutdown(assoc_id, "IO broker error");
      remove_association(assoc_id);
      return;
    }
  })) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

void sctp_network_server_impl::mark_connection_as_complete(const transport_layer_address& addr)
{
  auto pending_it = std::find_if(pending_connects.begin(),
                                 pending_connects.end(),
                                 [&addr](const pending_connect& pending) { return pending.contains(addr); });

  /// If DTLS is not configured, mark connection as complete. Otherwise, wait for the DTLS handshake before
  /// signaling the connection is set up to upper layers.
  if (pending_it != pending_connects.end()) {
    pending_it->event.set(true);
  }
}

void sctp_network_server_impl::handle_cannot_start_association(int             assoc_id,
                                                               const sockaddr& src_addr,
                                                               socklen_t       src_addr_len)
{
  transport_layer_address addr = transport_layer_address::create_from_sockaddr(src_addr, src_addr_len);

  logger.info("{} assoc={}: SCTP association could not start (peer_addr={})", node_cfg.if_name, assoc_id, addr);

  // Signal pending connect failure.
  auto pending_it = std::find_if(pending_connects.begin(),
                                 pending_connects.end(),
                                 [&addr](const pending_connect& pending) { return pending.contains(addr); });
  if (pending_it != pending_connects.end()) {
    pending_it->event.set(false);
  } else {
    logger.warning("{}: SCTP_CANT_STR_ASSOC for unknown peer {}", node_cfg.if_name, addr);
  }
}

void sctp_network_server_impl::handle_association_shutdown(int assoc_id, const char* cause)
{
  auto assoc_it = associations.find(assoc_id);
  if (assoc_it == associations.end()) {
    logger.error("{} assoc={}: Failed to shutdown SCTP association. Cause: SCTP association Id not found",
                 node_cfg.if_name,
                 assoc_id);
    return;
  }

  // The business domain or the peer side wishes to close the association.
  // Signal that the business domain should stop sending new SCTP data (including the EOF, which would fail anyway).
  bool prev = assoc_it->second.association_shutdown_received->exchange(true);
  if (not prev and cause != nullptr) {
    // The association sender didn't yet close the connection and the association was closed by the peer side.
    logger.info("{} assoc={}: SCTP association was shut down (client_addr={}). Cause: {}",
                node_cfg.if_name,
                assoc_it->first,
                assoc_it->second.addr,
                cause);
  }
}

void sctp_network_server_impl::handle_sctp_shutdown_comp(int assoc_id)
{
  remove_association(assoc_id);
}

void sctp_network_server_impl::handle_sctp_comm_lost(int assoc_id)
{
  handle_association_shutdown(assoc_id, "SCTP_COMM_LOST");
  remove_association(assoc_id);
}

void sctp_network_server_impl::remove_association(int assoc_id)
{
  auto assoc_it = associations.find(assoc_id);
  if (assoc_it == associations.end()) {
    logger.error("{} assoc={}: Failed to remove SCTP association. Cause: SCTP association Id not found",
                 node_cfg.if_name,
                 assoc_id);
    return;
  }

  // Remove association.
  // Note: Deleting the recv notifier should trigger the deletion of the sender interface.
  associations.erase(assoc_it);
}

bool sctp_network_server_impl::listen()
{
  if (node_cfg.bind_addresses.empty()) {
    if (node_cfg.bind_addresses[0].empty()) {
      logger.error("{}: Cannot listen to new SCTP associations if an address to bind to is not provided",
                   node_cfg.if_name);
      return false;
    }
  }

  if (not socket.listen()) {
    return false;
  }

  if (not subscribe_to_broker()) {
    return false;
  }

  return true;
}

std::optional<uint16_t> sctp_network_server_impl::get_listen_port()
{
  return socket.get_bound_port();
}

bool sctp_network_server_impl::subscribe_to_broker()
{
  socket.release();
  io_sub = broker.register_fd(
      unique_fd(socket.fd().value()),
      io_rx_executor,
      [this]() { receive(); },
      [this](io_broker::error_code code) {
        logger.info("Connection loss due to IO error code={}.", (int)code);
        defer_socket_shutdown(nullptr);
      });
  return io_sub.registered();
}

std::unique_ptr<sctp_network_server> sctp_network_server_impl::create(const sctp_network_gateway_config& sctp_cfg,
                                                                      io_broker&                         broker_,
                                                                      task_executor&                    io_rx_executor_,
                                                                      task_executor&                    app_exec_,
                                                                      sctp_network_association_factory& assoc_factory_)
{
  // Validate arguments
  if (sctp_cfg.if_name.empty()) {
    ocudulog::fetch_basic_logger("SCTP-GW").error("Cannot create SCTP server. Cause: No name was provided");
    return nullptr;
  }
  if (sctp_cfg.bind_addresses.empty()) {
    ocudulog::fetch_basic_logger("SCTP-GW").error("{}: Cannot create SCTP server without bind addresses",
                                                  sctp_cfg.if_name);
    return nullptr;
  }

  if (sctp_cfg.bind_addresses[0].empty()) {
    ocudulog::fetch_basic_logger("SCTP-GW").error("{}: Cannot create SCTP server without bind address",
                                                  sctp_cfg.if_name);
    return nullptr;
  }

  // Create a SCTP server instance.
  std::unique_ptr<sctp_network_server_impl> server{
      new sctp_network_server_impl(sctp_cfg, broker_, io_rx_executor_, app_exec_, assoc_factory_)};

  // Create a socket and bind it to the provided address.
  if (not server->create_and_bind()) {
    server->stop();
    return nullptr;
  }

  return server;
}
