// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI

#pragma once

#include "radio_zmq_connection_parser.h"
#include "radio_zmq_rx_channel_fsm.h"
#include "ocudu/adt/blocking_queue.h"
#include "ocudu/adt/complex.h"
#include "ocudu/ocudulog/ocudulog.h"
#include "ocudu/radio/radio_event_notifier.h"
#include "ocudu/support/executors/flow_probe.h"
#include "ocudu/support/executors/task_executor.h"
#include "ocudu/support/synchronization/stop_event.h"
#include <zmq.h>

namespace ocudu {

/// Radio receive channel over ZeroMQ socket.
class radio_zmq_rx_channel
{
  /// Indicates the stream identifier. Used for notifying events.
  unsigned stream_id;
  /// Channel identifier. Used for notifying events.
  unsigned channel_id;
  /// Indicates the current state of the stream.
  radio_zmq_rx_channel_fsm state_fsm;
  /// Stop control.
  rt_stop_event_source stop_control;
  /// Flow instrumentation probe (debug aid for cross-platform comparison).
  flow_probe rx_probe{"zmq_rx"};
  /// ZMQ socket.
  void* sock = nullptr;
  /// Socket that receives the events of the ZMQ socket, which tell when its peer is lost.
  void* monitor = nullptr;
  /// Address of the monitor endpoint.
  std::string monitor_address;
  /// ZMQ socket type.
  int socket_type;
  /// Logger.
  ocudulog::basic_logger& logger;
  /// Stores transmit buffer.
  blocking_queue<cf_t> circular_buffer;
  /// Transmission buffer.
  std::vector<cf_t> buffer;
  /// ZMQ context.
  void* context;
  /// Notification handler.
  radio_event_notifier& notification_handler;
  /// Asynchronous task executor.
  task_executor& async_executor;
#if defined(OCUDU_FLOW_PROBES)
  /// [zmq-probe] instrumentation (compiled only with ENABLE_FLOW_PROBES): timestamp of the pending request, for the
  /// reply latency measurement.
  std::chrono::steady_clock::time_point pending_request_since;
#endif

public:
  /// Describes the necessary parameters to create a ZMQ Tx channel.
  struct channel_description {
    /// Indicates the socket type.
    int socket_type;
    /// Indicates whether the socket binds or connects.
    radio_zmq_connection_mode connection = radio_zmq_connection_mode::connect;
    /// Indicates the address to bind or connect.
    std::string address;
    /// Stream identifier.
    unsigned stream_id;
    /// Channel identifier.
    unsigned channel_id;
    /// Stream identifier string.
    std::string channel_id_str;
    /// Logging level.
    ocudulog::basic_levels log_level;
    /// Indicates the socket send and receive timeout in milliseconds. It is ignored if it is zero.
    unsigned trx_timeout_ms;
    /// Indicates the socket linger timeout in milliseconds. If is ignored if trx_timeout_ms is zero.
    unsigned linger_timeout_ms;
    /// Buffer size.
    unsigned buffer_size;
  };

  radio_zmq_rx_channel(void*                      zmq_context,
                       const channel_description& config,
                       radio_event_notifier&      notification_handler,
                       task_executor&             async_executor_);

  ~radio_zmq_rx_channel();

  bool is_successful() const { return state_fsm.is_running(); }

  void start();

  void stop();

  /// \brief Receives samples into \c buffer.
  /// \param[in,out] buffer Buffer of samples to fill.
  /// \return True when the peer delivered the whole buffer, false when the wait for it expired and the buffer
  ///         carries silence instead. A caller must not treat the two the same: silence that reaches the
  ///         processing chain as if it were a delivered block is what stalls it.
  bool receive(span<cf_t> buffer);

private:
  /// Parameters to reopen the socket.
  channel_description description;

  /// Creates the socket and its monitor, and connects the socket to the peer.
  bool open_socket();

  /// Closes the monitor and the socket.
  void close_socket();

  /// Reads the pending events of the socket and notifies them to the FSM.
  void process_monitor();

  void send_request();

  void receive_response();

  void run_async();
};

} // namespace ocudu
