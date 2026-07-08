/* ap-rtsp-client.c — async RTSP/1.0 client for the AirPlay protocol control channel
 *
 * GLib/Gio async RTSP client for the AirPlay protocol control channel. Requests are
 * "METHOD url RTSP/1.0" with an auto CSeq; responses are matched to pending
 * requests by CSeq. The client is internally reference counted and holds a ref
 * across every pending async I/O, so tearing it down mid-handshake (cancel +
 * unref) can never use freed memory.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <string.h>
#include <stdlib.h>
#include "ap-rtsp-client.h"

typedef struct
{
  guint32         cseq;
  ApRtspReplyFunc reply;
  gpointer        user_data;
} Pending;

struct _ApRtspClient
{
  grefcount           ref;

  gchar              *host;
  guint16             port;
  gchar              *session_id;
  gchar              *url;
  gchar              *local_ip;

  GCancellable       *cancellable;
  GSocketClient      *sock_client;
  GSocketConnection  *conn;
  GInputStream       *istream;   /* borrowed from conn */
  GOutputStream      *ostream;   /* borrowed from conn */

  guint32             cseq;
  GByteArray         *in_buf;    /* plaintext awaiting response parsing */
  GByteArray         *cipher_in; /* raw ciphertext awaiting whole-block decrypt */
  ApCipher           *cipher; /* owned; NULL until pairing installs it */
  guint8              read_chunk[8192];

  GQueue              pending; /* Pending*  awaiting a reply */
  GQueue              out_queue; /* GBytes*   awaiting write   */
  gboolean            writing;
  gboolean            connected;

  ApRtspConnectedFunc on_connected;
  ApRtspErrorFunc     on_error;
  gpointer            cb_data;
};

static void start_read (ApRtspClient *self);
static void maybe_write (ApRtspClient *self);

static ApRtspClient *
client_ref (ApRtspClient *self)
{
  g_ref_count_inc (&self->ref);
  return self;
}

static void
client_finalize (ApRtspClient *self)
{
  Pending *p;
  GBytes *b;

  g_clear_object (&self->cancellable);
  g_clear_object (&self->conn);        /* also closes the borrowed streams */
  g_clear_object (&self->sock_client);
  if (self->cipher)
    ap_cipher_free (self->cipher);
  if (self->in_buf)
    g_byte_array_unref (self->in_buf);
  if (self->cipher_in)
    g_byte_array_unref (self->cipher_in);
  while ((p = g_queue_pop_head (&self->pending)) != NULL)
    g_free (p);
  while ((b = g_queue_pop_head (&self->out_queue)) != NULL)
    g_bytes_unref (b);
  g_free (self->host);
  g_free (self->session_id);
  g_free (self->url);
  g_free (self->local_ip);
  g_free (self);
}

static void
client_unref (ApRtspClient *self)
{
  if (g_ref_count_dec (&self->ref))
    client_finalize (self);
}

ApRtspClient *
ap_rtsp_client_new (const gchar *host, guint16 port)
{
  ApRtspClient *self = g_new0 (ApRtspClient, 1);

  g_ref_count_init (&self->ref);
  self->host = g_strdup (host);
  self->port = port;
  self->cancellable = g_cancellable_new ();
  self->sock_client = g_socket_client_new ();
  self->in_buf = g_byte_array_new ();
  self->cipher_in = g_byte_array_new ();
  g_queue_init (&self->pending);
  g_queue_init (&self->out_queue);
  self->session_id = g_strdup_printf ("%u", g_random_int ());
  return self;
}

void
ap_rtsp_client_free (ApRtspClient *self)
{
  if (!self)
    return;
  g_cancellable_cancel (self->cancellable);
  self->connected = FALSE;
  client_unref (self);
}

void
ap_rtsp_client_set_callbacks (ApRtspClient *self,
                              ApRtspConnectedFunc connected,
                              ApRtspErrorFunc error, gpointer user_data)
{
  self->on_connected = connected;
  self->on_error = error;
  self->cb_data = user_data;
}

void
ap_rtsp_client_set_cipher (ApRtspClient *self, ApCipher *cipher)
{
  if (self->cipher)
    ap_cipher_free (self->cipher);
  self->cipher = cipher;
}

gboolean
ap_rtsp_client_is_connected (ApRtspClient *self)
{
  return self->connected;
}
const gchar *
ap_rtsp_client_get_url (ApRtspClient *self)
{
  return self->url;
}
const gchar *
ap_rtsp_client_get_local_ip (ApRtspClient *self)
{
  return self->local_ip;
}

static void
report_error (ApRtspClient *self, GError *err, const gchar *fallback)
{
  if (err && g_error_matches (err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return;
  if (self->on_error)
    self->on_error (self->cb_data, err ? err->message : fallback);
}

/* ---- response parsing ---- */

static Pending *
take_pending (ApRtspClient *self, guint32 cseq)
{
  GList *l;

  for (l = self->pending.head; l; l = l->next)
    {
      Pending *p = l->data;
      if (p->cseq == cseq)
        {
          g_queue_delete_link (&self->pending, l);
          return p;
        }
    }
  /* Fall back to FIFO if the peer omitted/!matched CSeq. */
  return g_queue_pop_head (&self->pending);
}

/* What a receiver may send us: replies are small (plists, TLVs). */
#define AP_RTSP_MAX_HEADER (16 * 1024)
#define AP_RTSP_MAX_BODY (1024 * 1024)

typedef enum {
  PARSE_NEED_MORE,
  PARSE_DISPATCHED,
  PARSE_ERROR,
} ParseResult;

/* Parse one complete response out of in_buf if present. PARSE_DISPATCHED: one
 * was dispatched (and consumed), so the caller can loop. */
static ParseResult
parse_one_response (ApRtspClient *self)
{
  guint8 *data = self->in_buf->data;
  gsize len = self->in_buf->len;
  gsize i, hdr_end = 0;
  gboolean found = FALSE;
  gchar **lines;
  int status = 0;
  guint32 cseq = 0;
  gsize content_length = 0;
  GHashTable *headers;
  Pending *p;

  for (i = 0; i + 4 <= MIN (len, AP_RTSP_MAX_HEADER); i++)
    {
      if (data[i] == '\r' && data[i + 1] == '\n' && data[i + 2] == '\r' && data[i + 3] == '\n')
        {
          hdr_end = i + 4;
          found = TRUE;
          break;
        }
    }
  if (!found)
    return len >= AP_RTSP_MAX_HEADER ? PARSE_ERROR : PARSE_NEED_MORE;

  headers = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);

  {
    gchar *hblock = g_strndup ((const gchar *) data, hdr_end - 4);
    lines = g_strsplit (hblock, "\r\n", -1);
    g_free (hblock);
  }
  if (lines[0])
    {
      /* "RTSP/1.0 200 OK" */
      const gchar *sp = strchr (lines[0], ' ');
      if (sp)
        status = atoi (sp + 1);
    }
  for (i = 1; lines[i] != NULL; i++)
    {
      gchar *colon = strchr (lines[i], ':');
      gchar *key, *val;
      if (!colon)
        continue;
      key = g_ascii_strdown (lines[i], colon - lines[i]);
      val = g_strdup (colon + 1);
      g_strstrip (val);
      g_hash_table_replace (headers, key, val);
    }
  g_strfreev (lines);

  {
    const gchar *cl = g_hash_table_lookup (headers, "content-length");
    const gchar *cs = g_hash_table_lookup (headers, "cseq");
    guint64 v = 0;

    if (cl && !g_ascii_string_to_unsigned (cl, 10, 0, AP_RTSP_MAX_BODY, &v, NULL))
      {
        g_hash_table_unref (headers);
        return PARSE_ERROR;
      }
    content_length = v;
    if (cs)
      cseq = (guint32) g_ascii_strtoull (cs, NULL, 10);
  }

  if (content_length > len - hdr_end)
    {
      /* Body not fully arrived yet. */
      g_hash_table_unref (headers);
      return PARSE_NEED_MORE;
    }

  p = take_pending (self, cseq);
  if (p)
    {
      const guint8 *body = content_length ? (self->in_buf->data + hdr_end) : NULL;
      /* Fire-and-forget requests (e.g. /feedback) queue a NULL reply; their
       * response is simply discarded rather than dispatched. */
      if (p->reply)
        p->reply (p->user_data, status, headers, body, content_length);
      g_free (p);
    }
  g_hash_table_unref (headers);

  /* p->reply may have freed/cancelled us; re-check before touching in_buf.
   * We hold a ref for the duration (from read_cb), so self is still valid. */
  if (g_cancellable_is_cancelled (self->cancellable))
    return PARSE_NEED_MORE;
  g_byte_array_remove_range (self->in_buf, 0, hdr_end + content_length);
  return PARSE_DISPATCHED;
}

/* Move @n freshly-read bytes into the plaintext in_buf, decrypting whole AEAD
 * blocks first when the control cipher is installed. Returns FALSE on a
 * decrypt/authentication failure. */
static gboolean
feed_input (ApRtspClient *self, const guint8 *raw, gsize n)
{
  uint8_t *plain = NULL;
  gssize consumed;
  gsize plain_len = 0;

  if (self->cipher == NULL)
    {
      g_byte_array_append (self->in_buf, raw, n);
      return TRUE;
    }
  g_byte_array_append (self->cipher_in, raw, n);
  consumed = ap_cipher_decrypt (self->cipher, self->cipher_in->data,
                                self->cipher_in->len, &plain, &plain_len);
  if (consumed < 0)
    return FALSE;
  if (plain && plain_len)
    g_byte_array_append (self->in_buf, plain, plain_len);
  free (plain);
  if (consumed > 0)
    g_byte_array_remove_range (self->cipher_in, 0, consumed);
  return TRUE;
}

static void
read_cb (GObject *src, GAsyncResult *res, gpointer data)
{
  ApRtspClient *self = data;
  GError *err = NULL;
  gssize n = g_input_stream_read_finish (G_INPUT_STREAM (src), res, &err);
  ParseResult parsed;

  if (n < 0)
    {
      report_error (self, err, "read failed");
      g_clear_error (&err);
      self->connected = FALSE;
      client_unref (self);
      return;
    }
  if (n == 0)
    {
      if (!g_cancellable_is_cancelled (self->cancellable) && self->on_error)
        self->on_error (self->cb_data, "connection closed by peer");
      self->connected = FALSE;
      client_unref (self);
      return;
    }

  if (!feed_input (self, self->read_chunk, n))
    {
      if (!g_cancellable_is_cancelled (self->cancellable) && self->on_error)
        self->on_error (self->cb_data, "control channel decryption failed");
      self->connected = FALSE;
      client_unref (self);
      return;
    }
  while ((parsed = parse_one_response (self)) == PARSE_DISPATCHED)
    ;
  if (parsed == PARSE_ERROR)
    {
      if (!g_cancellable_is_cancelled (self->cancellable) && self->on_error)
        self->on_error (self->cb_data, "malformed response");
      self->connected = FALSE;
      client_unref (self);
      return;
    }

  if (!g_cancellable_is_cancelled (self->cancellable))
    start_read (self);
  client_unref (self);
}

static void
start_read (ApRtspClient *self)
{
  g_input_stream_read_async (self->istream, self->read_chunk, sizeof (self->read_chunk),
                             G_PRIORITY_DEFAULT, self->cancellable, read_cb, client_ref (self));
}

/* ---- write path ---- */

static void
write_cb (GObject *src, GAsyncResult *res, gpointer data)
{
  ApRtspClient *self = data;
  GError *err = NULL;
  gsize written = 0;
  GBytes *b;

  self->writing = FALSE;
  if (!g_output_stream_write_all_finish (G_OUTPUT_STREAM (src), res, &written, &err))
    {
      report_error (self, err, "write failed");
      g_clear_error (&err);
      self->connected = FALSE;
      client_unref (self);
      return;
    }
  if ((b = g_queue_pop_head (&self->out_queue)) != NULL)
    g_bytes_unref (b);
  if (!g_cancellable_is_cancelled (self->cancellable))
    maybe_write (self);
  client_unref (self);
}

static void
maybe_write (ApRtspClient *self)
{
  GBytes *b;
  gsize sz;
  const void *d;

  if (self->writing || !self->connected || g_queue_is_empty (&self->out_queue))
    return;
  b = g_queue_peek_head (&self->out_queue);        /* stays alive until write_cb pops it */
  d = g_bytes_get_data (b, &sz);
  self->writing = TRUE;
  g_output_stream_write_all_async (self->ostream, d, sz, G_PRIORITY_DEFAULT,
                                   self->cancellable, write_cb, client_ref (self));
}

gboolean
ap_rtsp_client_request (ApRtspClient *self,
                        const gchar *method, const gchar *url,
                        GHashTable *headers,
                        const gchar *content_type,
                        const guint8 *body, gsize body_len,
                        ApRtspReplyFunc reply, gpointer user_data)
{
  GString *s;
  Pending *p;
  GBytes *b;
  gsize slen;
  gchar *sdata;
  guint32 cseq;

  if (!self->connected)
    return FALSE;

  cseq = ++self->cseq;

  s = g_string_new (NULL);
  /* Once the control cipher is installed Apple's clients switch the request
   * line to HTTP/1.1; before that it is RTSP/1.0. EXCEPTION: /fp-setup is always
   * RTSP/1.0 even post-cipher (verified against a real iPhone capture) — the
   * receiver routes it by protocol and 404s the HTTP/1.1 form. */
  gboolean force_rtsp = (url && strstr (url, "/fp-setup") != NULL);
  g_string_append_printf (s, "%s %s %s\r\n", method, url,
                          (self->cipher && !force_rtsp) ? "HTTP/1.1" : "RTSP/1.0");
  g_string_append_printf (s, "CSeq: %u\r\n", cseq);
  if (headers)
    {
      GHashTableIter it;
      gpointer k, v;
      g_hash_table_iter_init (&it, headers);
      while (g_hash_table_iter_next (&it, &k, &v))
        g_string_append_printf (s, "%s: %s\r\n", (const gchar *) k, (const gchar *) v);
    }
  if (content_type && body)
    g_string_append_printf (s, "Content-Type: %s\r\nContent-Length: %zu\r\n",
                            content_type, body_len);
  g_string_append (s, "\r\n");
  if (content_type && body)
    g_string_append_len (s, (const gchar *) body, body_len);

  p = g_new0 (Pending, 1);
  p->cseq = cseq;
  p->reply = reply;
  p->user_data = user_data;
  g_queue_push_tail (&self->pending, p);

  slen = s->len;
  sdata = g_string_free (s, FALSE);
  if (self->cipher)
    {
      uint8_t *enc = NULL;
      size_t enc_len = 0;
      ssize_t r = ap_cipher_encrypt (self->cipher, (const uint8_t *) sdata, slen,
                                     &enc, &enc_len);
      g_free (sdata);
      if (r < 0)
        {
          /* Drop the pending we just queued; the request cannot be sent. */
          g_queue_remove (&self->pending, p);
          g_free (p);
          return FALSE;
        }
      b = g_bytes_new_take (enc, enc_len);
    }
  else
    b = g_bytes_new_take (sdata, slen);
  g_queue_push_tail (&self->out_queue, b);

  maybe_write (self);
  return TRUE;
}

/* ---- connect ---- */

static void
connect_cb (GObject *src, GAsyncResult *res, gpointer data)
{
  ApRtspClient *self = data;
  GError *err = NULL;
  GSocketConnection *conn;
  GSocketAddress *la;

  conn = g_socket_client_connect_to_host_finish (G_SOCKET_CLIENT (src), res, &err);
  if (!conn)
    {
      report_error (self, err, "connect failed");
      g_clear_error (&err);
      client_unref (self);
      return;
    }

  self->conn = conn;
  self->istream = g_io_stream_get_input_stream (G_IO_STREAM (conn));
  self->ostream = g_io_stream_get_output_stream (G_IO_STREAM (conn));

  la = g_socket_connection_get_local_address (conn, NULL);
  if (la && G_IS_INET_SOCKET_ADDRESS (la))
    {
      GInetAddress *ia = g_inet_socket_address_get_address (G_INET_SOCKET_ADDRESS (la));
      self->local_ip = g_inet_address_to_string (ia);
    }
  g_clear_object (&la);
  self->url = g_strdup_printf ("rtsp://%s/%s",
                               self->local_ip ? self->local_ip : "0.0.0.0", self->session_id);

  self->connected = TRUE;
  start_read (self);
  if (self->on_connected)
    self->on_connected (self->cb_data);
  client_unref (self);
}

void
ap_rtsp_client_connect (ApRtspClient *self)
{
  g_socket_client_connect_to_host_async (self->sock_client, self->host, self->port,
                                         self->cancellable, connect_cb, client_ref (self));
}
