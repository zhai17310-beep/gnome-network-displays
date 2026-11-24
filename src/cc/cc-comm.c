/* cc-comm.c
 *
 * Copyright 2022 Anupam Kumar <kyteinsky@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "cc-comm.h"

/* function decl */
static void cc_comm_close_connection (CcComm *comm,
                                      GError *error);

/* DEBUG HEX DUMP */

static void
cc_comm_dump_message (const gchar *msg_head, const guint8 *data, gsize len)
{
#if 0
  g_autoptr(GString) line = NULL;

  g_debug ("CcComm: %s", msg_head);

  line = g_string_new ("");
  /* Dump the buffer. */
  for (gsize i = 0; i < len; i++)
    {
      g_string_append_printf (line, "%02x ", data[i]);
      if ((i + 1) % 16 == 0)
        {
          g_debug ("%s", line->str);
          g_string_set_size (line, 0);
        }
    }

  if (line->len)
    g_debug ("%s", line->str);
#endif
}

static void
cc_comm_parse_received_data (CcComm *comm, GByteArray *arr)
{
  Cast__Channel__CastMessage *message;

  message = cast__channel__cast_message__unpack (NULL, arr->len, arr->data);
  if (message == NULL)
    {
      g_warning ("CcComm: Failed to unpack received data");
      return;
    }

  comm->closure->message_received_cb (comm->closure->userdata, message);

  cast__channel__cast_message__free_unpacked (message, NULL);
}

static gboolean
cc_comm_accept_certificate (GTlsClientConnection *conn,
                            GTlsCertificate      *cert,
                            GTlsCertificateFlags  errors,
                            gpointer              user_data)
{
  /* chromecast uses a self-signed certificate */
  if (errors & G_TLS_CERTIFICATE_UNKNOWN_CA || errors & G_TLS_CERTIFICATE_BAD_IDENTITY)
    return TRUE;

  g_print ("Certificate would have been rejected ( ");
  if (errors & G_TLS_CERTIFICATE_UNKNOWN_CA)
    g_print ("unknown-ca ");
  if (errors & G_TLS_CERTIFICATE_BAD_IDENTITY)
    g_print ("bad-identity ");
  if (errors & G_TLS_CERTIFICATE_NOT_ACTIVATED)
    g_print ("not-activated ");
  if (errors & G_TLS_CERTIFICATE_EXPIRED)
    g_print ("expired ");
  if (errors & G_TLS_CERTIFICATE_REVOKED)
    g_print ("revoked ");
  if (errors & G_TLS_CERTIFICATE_INSECURE)
    g_print ("insecure ");
  g_print (") but accepting anyway.\n");

  return TRUE;
}

static gboolean
on_read_bytes (GPollableInputStream *istream, CcComm *comm)
{
  g_autoptr(GObject) owner = comm->owner ? g_object_ref (comm->owner) : NULL;
  guint8 tmp_buffer[4096];
  gssize io_bytes;   /* signed: read_nonblocking returns -1 on WOULD_BLOCK/error */

  g_autoptr(GError) err = NULL;

  /* Cast messages are length-prefixed (BE32 size + protobuf body) but arrive on
   * a byte stream: one wakeup can carry a partial header, a partial body, or
   * SEVERAL messages back-to-back (heartbeat + status). Reads therefore go
   * through a persistent accumulator and only complete frames are parsed off
   * its front. Chunked reads sized to one message's remainder would overshoot
   * into the next message, concatenate the two, and fail the protobuf unpack
   * for both — losing, among others, the receiver's heartbeat PING. */
  if (comm->read_buf == NULL)
    comm->read_buf = g_byte_array_new ();

  g_autoptr(GByteArray) read_buf = g_byte_array_ref (comm->read_buf);

  /* Drain what is available, but read at most one maximal frame per wakeup:
   * a peer that keeps sending must not hold the main loop or grow the buffer
   * without bound. The watch fires again for whatever is left. */
  io_bytes = 1;
  while (read_buf->len < 4 + CC_MAX_MSG_SIZE)
    {
      io_bytes = g_pollable_input_stream_read_nonblocking (istream, tmp_buffer,
                                                           sizeof (tmp_buffer),
                                                           comm->cancellable, &err);
      if (io_bytes <= 0)
        break;
      g_byte_array_append (read_buf, tmp_buffer, (guint) io_bytes);
    }

  if (g_error_matches (err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return FALSE;   /* our own shutdown */

  /* Dispatch every complete frame accumulated so far — also on EOF, so
   * whatever was fully received still gets handled before the teardown. */
  while (read_buf->len >= 4)
    {
      guint32 message_size;

      memcpy (&message_size, read_buf->data, 4);
      message_size = GUINT32_FROM_BE (message_size);

      if (message_size == 0 || message_size > CC_MAX_MSG_SIZE)
        {
          GError *error_ = g_error_new (CC_ERROR, CC_ERROR_TLS_READ_FAILED,
                                        "Nonsensical cast message size %u — desynced or corrupt stream",
                                        message_size);
          g_warning ("CcComm: %s", error_->message);
          cc_comm_close_connection (comm, error_);
          return FALSE;
        }

      if (read_buf->len < 4 + (gsize) message_size)
        break;   /* incomplete frame: wait for the rest */

      {
        g_autoptr(GByteArray) message = g_byte_array_sized_new (message_size);

        g_byte_array_append (message, read_buf->data + 4, message_size);
        g_byte_array_remove_range (read_buf, 0, 4 + message_size);

        cc_comm_dump_message ("Received message bytes:", message->data, message->len);
        cc_comm_parse_received_data (comm, message);
        /* Dispatch may finish the connection or replace it reentrantly. The
         * retained buffer makes its identity an unambiguous session fence. */
        if (comm->read_buf != read_buf)
          return FALSE;
      }
    }

  /* A closed or reset connection — EOF, or any error other than a transient
   * WOULD_BLOCK — must surface now. Just dropping the read watch would leave
   * the session hanging until cc-ctrl's ping watchdog eventually times out.
   * (CANCELLED is our own shutdown, handled above.) */
  if (io_bytes == 0 ||
      (err && !g_error_matches (err, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK)))
    {
      GError *error_ = g_error_new (CC_ERROR, CC_ERROR_TLS_READ_FAILED,
                                    "Cast channel read failed: %s",
                                    err ? err->message : "connection closed by remote");

      g_debug ("CcComm: %s", error_->message);
      cc_comm_close_connection (comm, error_);
      return FALSE;
    }

  return TRUE;   /* WOULD_BLOCK: keep the watch, wait for more */
}

static gchar *
get_local_address_from_connection (GSocket *socket, GError **error)
{
  GInetSocketAddress *inet_sock_addr = NULL;

  g_autoptr(GInetAddress) inet_addr = NULL;

  inet_sock_addr = G_INET_SOCKET_ADDRESS (g_socket_get_local_address (socket, error));
  if (!inet_sock_addr)
    return NULL;

  inet_addr = g_inet_socket_address_get_address (inet_sock_addr);

  return g_inet_address_to_string (inet_addr);
}

/* The object embedding a CcComm can be dropped while its handshake runs, so
 * the callback reaches the comm only while that object is alive. */
typedef struct
{
  CcComm  *comm;
  GWeakRef owner;
  gboolean has_owner;
} HandshakeData;

static void
tls_handshake_cb (GObject      *source_object,
                  GAsyncResult *res,
                  gpointer      user_data)
{
  g_autoptr(GError) error = NULL;
  HandshakeData *data = user_data;
  g_autoptr(GObject) owner = g_weak_ref_get (&data->owner);
  gboolean owner_gone = data->has_owner && owner == NULL;
  CcComm *comm = data->comm;
  GInputStream *istream;
  gboolean success;

  GTlsConnection *tls_conn = G_TLS_CONNECTION (source_object);

  g_weak_ref_clear (&data->owner);
  g_free (data);

  success = g_tls_connection_handshake_finish (tls_conn, res, &error);

  if (owner_gone || g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return;

  /* Stopped, and maybe started again, while the handshake ran. */
  if (comm->con != G_IO_STREAM (tls_conn))
    return;

  if (!success)
    {
      GError *error_ = g_error_new (CC_ERROR,
                                    CC_ERROR_HANDSHAKE_FAILED,
                                    "Failed to perform TLS handshake: %s",
                                    error ? error->message : "none");
      g_warning ("CcComm: %s", error_->message);
      cc_comm_close_connection (comm, error_);
      return;
    }

  istream = g_io_stream_get_input_stream (comm->con);
  comm->input_source = g_pollable_input_stream_create_source (G_POLLABLE_INPUT_STREAM (istream),
                                                              comm->cancellable);
  g_source_set_callback (comm->input_source, (GSourceFunc) on_read_bytes, comm, NULL);
  g_source_attach (comm->input_source, NULL);
  g_debug ("CcComm: Input source attached for async reads");

  comm->closure->handshake_completed (comm->closure->userdata);
}

gboolean
cc_comm_make_connection (CcComm *comm, gchar *remote_address, GError **error)
{
  g_autoptr(GSocket) socket = NULL;
  GSocketType socket_type;
  GSocketFamily socket_family;
  GSocketConnectable * connectable;
  GIOStream *tls_conn;

  g_autoptr(GSocketAddressEnumerator) enumerator = NULL;

  /* we must be disconnected */
  g_assert (comm->con == NULL);

  socket_type = G_SOCKET_TYPE_STREAM;
  socket_family = G_SOCKET_FAMILY_IPV4;
  socket = g_socket_new (socket_family, socket_type, G_SOCKET_PROTOCOL_DEFAULT, error);
  if (socket == NULL)
    {
      g_warning ("CcComm: Failed to create socket");
      return FALSE;
    }

  connectable = g_network_address_parse (remote_address, 8009, error);
  if (connectable == NULL)
    {
      g_warning ("CcComm: Failed to create connectable");
      return FALSE;
    }

  enumerator = g_socket_connectable_enumerate (connectable);
  while (TRUE)
    {
      g_autoptr(GSocketAddress) address = g_socket_address_enumerator_next (enumerator, comm->cancellable, error);
      if (address == NULL)
        {
          g_warning ("CcComm: Failed to create address");
          return FALSE;
        }

      if (g_socket_connect (socket, address, comm->cancellable, error))
        break;
    }

  comm->con = G_IO_STREAM (g_socket_connection_factory_create_connection (socket));

  tls_conn = g_tls_client_connection_new (comm->con, connectable, error);
  if (tls_conn == NULL)
    {
      g_warning ("CcComm: Failed to create TLS connection:");
      return FALSE;
    }

  g_signal_connect (tls_conn, "accept-certificate", G_CALLBACK (cc_comm_accept_certificate), NULL);
  g_object_unref (comm->con);

  comm->con = G_IO_STREAM (tls_conn);

  g_debug ("CcComm: Connecting to: %s", remote_address);
  g_debug ("CcComm: Starting TLS handshake async...");

  {
    HandshakeData *data = g_new0 (HandshakeData, 1);

    data->comm = comm;
    data->has_owner = comm->owner != NULL;
    g_weak_ref_init (&data->owner, comm->owner);
    g_tls_connection_handshake_async (G_TLS_CONNECTION (tls_conn),
                                      G_PRIORITY_DEFAULT,
                                      comm->cancellable,
                                      tls_handshake_cb,
                                      data);
  }

  /* Local address should be available regardless of the handshake */
  comm->local_address = get_local_address_from_connection (socket, error);
  if (!comm->local_address)
    {
      g_warning ("CcComm: Some error occurred trying to fetch the local address");
      return FALSE;
    }
  g_debug ("CcComm: Local address: %s", comm->local_address);

  /* remember the peer host so later phases (Cast mirroring) can log/use the
   * remote RTP endpoint — the receiver IP is not carried in the ANSWER. */
  comm->remote_address = g_strdup (remote_address);

  /* generate a unique sender id */
  comm->sender_id = g_strdup_printf ("%s%d", CC_DEFAULT_SENDER_ID, g_random_int_range (100, 1000));

  return TRUE;
}

static gboolean
cc_comm_tls_send (CcComm  * comm,
                  uint8_t * message,
                  gssize    size)
{
  GOutputStream *ostream;
  gssize io_bytes;

  g_autoptr(GError) err = NULL;

  if (g_cancellable_is_cancelled (comm->cancellable))
    return FALSE;

  if (!G_IS_TLS_CONNECTION (comm->con))
    {
      GError *error_ = g_error_new (CC_ERROR,
                                    CC_ERROR_NO_TLS_CONN,
                                    "TLS connection not found");
      g_warning ("CcComm: %s", error_->message);
      cc_comm_close_connection (comm, error_);
      return FALSE;
    }

  cc_comm_dump_message ("Sending message bytes:", message, size);

  ostream = g_io_stream_get_output_stream (G_IO_STREAM (comm->con));

  /* start sending data synchronously */
  while (size > 0)
    {
      io_bytes = g_output_stream_write (ostream, message, size, comm->cancellable, &err);

      if (io_bytes <= 0)
        {
          /* Expected once the remote has closed; the caller reports the failure. */
          g_debug ("CcComm: Failed to write bytes in the stream: %s",
                   err ? err->message : "none");
          return FALSE;
        }

      size -= io_bytes;
    }

  return TRUE;
}

static void
cc_comm_build_message (Cast__Channel__CastMessage             *message,
                       gchar                                  *sender_id,
                       gchar                                  *destination_id,
                       CcMessageType                           message_type,
                       Cast__Channel__CastMessage__PayloadType payload_type,
                       ProtobufCBinaryData                    *binary_payload,
                       gchar                                  *utf8_payload)
{
  cast__channel__cast_message__init (message);

  message->protocol_version = CAST__CHANNEL__CAST_MESSAGE__PROTOCOL_VERSION__CASTV2_1_0;
  message->source_id = sender_id;
  message->destination_id = destination_id;

  switch (message_type)
    {
    case CC_MESSAGE_TYPE_AUTH:
      message->namespace_ = CC_NAMESPACE_AUTH;
      break;

    case CC_MESSAGE_TYPE_CONNECT:
    case CC_MESSAGE_TYPE_DISCONNECT:
      message->namespace_ = CC_NAMESPACE_CONNECTION;
      break;

    case CC_MESSAGE_TYPE_PING:
    case CC_MESSAGE_TYPE_PONG:
      message->namespace_ = CC_NAMESPACE_HEARTBEAT;
      break;

    case CC_MESSAGE_TYPE_RECEIVER:
      message->namespace_ = CC_NAMESPACE_RECEIVER;
      break;

    case CC_MESSAGE_TYPE_MEDIA:
      message->namespace_ = CC_NAMESPACE_MEDIA;
      break;

    case CC_MESSAGE_TYPE_WEBRTC:
      message->namespace_ = CC_NAMESPACE_WEBRTC;
      break;

    default:
      g_assert_not_reached ();
    }

  message->payload_type = payload_type;
  switch (payload_type)
    {
    case CAST__CHANNEL__CAST_MESSAGE__PAYLOAD_TYPE__BINARY:
      message->payload_binary = *binary_payload;
      message->has_payload_binary = 1;
      break;

    case CAST__CHANNEL__CAST_MESSAGE__PAYLOAD_TYPE__STRING:
      message->payload_utf8 = utf8_payload;
      message->has_payload_binary = 0;
      break;

    default:
      g_assert_not_reached ();
    }
}

gboolean
cc_comm_send_request (CcComm       *comm,
                      gchar        *destination_id,
                      CcMessageType message_type,
                      gchar        *utf8_payload)
{
  Cast__Channel__CastMessage message;
  guint32 packed_size = 0;
  guint32 packed_size_be;
  g_autofree uint8_t *sock_buffer = NULL;

  switch (message_type)
    {
    /* CAST__CHANNEL__CAST_MESSAGE__PROTOCOL_VERSION__CASTV2_1_3 allows for binary payloads over utf8 */
    case CC_MESSAGE_TYPE_AUTH:
      {
        ProtobufCBinaryData binary_payload;
        binary_payload.data = NULL;
        binary_payload.len = 0;

        cc_comm_build_message (&message,
                               comm->sender_id,
                               destination_id,
                               message_type,
                               CAST__CHANNEL__CAST_MESSAGE__PAYLOAD_TYPE__BINARY,
                               &binary_payload,
                               NULL);
        break;
      }

    default:
      cc_comm_build_message (&message,
                             comm->sender_id,
                             destination_id,
                             message_type,
                             CAST__CHANNEL__CAST_MESSAGE__PAYLOAD_TYPE__STRING,
                             NULL,
                             utf8_payload);
    }

  packed_size = cast__channel__cast_message__get_packed_size (&message);
  sock_buffer = malloc (4 + packed_size);

  packed_size_be = GUINT32_TO_BE (packed_size);

  memcpy (sock_buffer, &packed_size_be, 4);
  cast__channel__cast_message__pack (&message, 4 + sock_buffer);

  /* An OFFER (WEBRTC) carries the media keys. */
  if (message_type != CC_MESSAGE_TYPE_PING &&
      message_type != CC_MESSAGE_TYPE_PONG &&
      message_type != CC_MESSAGE_TYPE_AUTH &&
      message_type != CC_MESSAGE_TYPE_WEBRTC)
    {
      g_debug ("CcComm: Sending message:");
      cc_json_helper_dump_message (&message, FALSE);
    }

  return cc_comm_tls_send (comm,
                           sock_buffer,
                           packed_size + 4);
}

static void
cc_comm_close_connection (CcComm *comm, GError *error)
{
  if (comm->closure)
    comm->closure->error_close_connection_cb (comm->closure->userdata, error);
  else
    g_clear_error (&error);
}

void
cc_comm_finish (CcComm *comm)
{
  g_autoptr(GError) error = NULL;
  g_debug ("CcComm: Finishing");

  g_clear_pointer (&comm->sender_id, g_free);
  g_clear_pointer (&comm->local_address, g_free);
  g_clear_pointer (&comm->remote_address, g_free);
  if (comm->read_buf)
    {
      g_byte_array_unref (comm->read_buf);
      comm->read_buf = NULL;
    }
  if (comm->input_source)
    {
      g_source_destroy (comm->input_source);
      g_clear_pointer (&comm->input_source, g_source_unref);
    }

  /* close the socket connection */
  if (comm->con != NULL)
    {
      if (!g_io_stream_close (G_IO_STREAM (comm->con), NULL, &error))
        g_warning ("CcComm: Error closing communication client connection: %s",
                   error ? error->message : "none");

      g_clear_object (&comm->con);
    }
}
