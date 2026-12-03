/* nd-wfd-mice-proto.h
 *
 * MICE (Miracast over Infrastructure Connection Establishment) Protocol
 * definitions based on [MS-MICE] specification.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* MICE Protocol Version (section 2.2) */
#define MICE_PROTOCOL_VERSION 0x01

/* MICE TCP Port (section 1.9) */
#define MICE_TCP_PORT 7250

/* MICE RTSP Port (default) */
#define MICE_RTSP_PORT 7236

/* MICE Command Types (section 2.2) */
typedef enum {
  MICE_CMD_SOURCE_READY       = 0x01,
  MICE_CMD_STOP_PROJECTION    = 0x02,
  MICE_CMD_SECURITY_HANDSHAKE = 0x03,
  MICE_CMD_SESSION_REQUEST    = 0x04,
  MICE_CMD_PIN_CHALLENGE      = 0x05,
  MICE_CMD_PIN_RESPONSE       = 0x06,
} MiceCommand;

/* MICE TLV Types (section 2.2.7) */
typedef enum {
  MICE_TLV_FRIENDLY_NAME      = 0x00,
  MICE_TLV_RTSP_PORT          = 0x02,
  MICE_TLV_SOURCE_ID          = 0x03,
  MICE_TLV_SECURITY_TOKEN     = 0x04,
  MICE_TLV_SECURITY_OPTIONS   = 0x05,
  MICE_TLV_PIN_CHALLENGE      = 0x06,
  MICE_TLV_PIN_RESPONSE_REASON = 0x07,
} MiceTlvType;

/* MICE Security Options Flags (section 2.2.7.5) */
typedef enum {
  MICE_SECURITY_USE_DTLS_STREAM_ENCRYPTION = (1 << 0),
  MICE_SECURITY_SINK_DISPLAYS_PIN          = (1 << 1),
} MiceSecurityOptions;

/* MICE PIN Response Reason Codes (section 2.2.7.7) */
typedef enum {
  MICE_PIN_RESPONSE_ACCEPTED        = 0x00,
  MICE_PIN_RESPONSE_WRONG_PIN       = 0x01,
  MICE_PIN_RESPONSE_INVALID_MESSAGE = 0x02,
} MicePinResponseReason;

/* Vendor Extension Attribute IDs (section 2.2.8) */
typedef enum {
  MICE_ATTR_CAPABILITY          = 0x2001,
  MICE_ATTR_HOST_NAME           = 0x2002,
  MICE_ATTR_BSSID               = 0x2003,
  MICE_ATTR_CONNECTION_PREFERENCE = 0x2004,
  MICE_ATTR_IP_ADDRESS          = 0x2005,
} MiceAttributeId;

/* Capability Attribute Flags (section 2.2.8.1) */
typedef enum {
  MICE_CAP_INFRASTRUCTURE_SUPPORT  = (1 << 0),
  MICE_CAP_STREAM_ENCRYPTION       = (1 << 1),
  MICE_CAP_PIN_SUPPORTED           = (1 << 5),
} MiceCapabilityFlags;

/* Connection Preference Transport IDs (section 2.2.8.4) */
typedef enum {
  MICE_TRANSPORT_INFRASTRUCTURE = 0x01,
  MICE_TRANSPORT_WFD            = 0x02,
} MiceTransportId;

/* TLV Length Constants */
#define MICE_TLV_RTSP_PORT_LEN 2
#define MICE_TLV_SOURCE_ID_LEN 16
#define MICE_TLV_SECURITY_OPTIONS_LEN 1
#define MICE_TLV_PIN_RESPONSE_REASON_LEN 1
#define MICE_TLV_PIN_CHALLENGE_LEN 32    /* SHA-256 hash length */

/* Maximum Friendly Name length in bytes (section 2.2.7.1) */
#define MICE_MAX_FRIENDLY_NAME_BYTES 520

/* BSSID length in bytes (section 2.2.8.3) */
#define MICE_BSSID_LEN 6

/* Capability Version field mask and shift (section 2.2.8.1) */
#define MICE_CAP_VERSION_MASK 0x1C
#define MICE_CAP_VERSION_SHIFT 2

/* WSC Vendor Extension constants (section 2.2.8) */
#define WSC_VENDOR_EXTENSION_ATTR 0x1049
#define MICE_WPS_OUI_BYTE0 0x00
#define MICE_WPS_OUI_BYTE1 0x01
#define MICE_WPS_OUI_BYTE2 0x37

G_END_DECLS
