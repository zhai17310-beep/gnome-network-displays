#pragma once

#include <gst/gst.h>

G_BEGIN_DECLS

#define WFD_TYPE_LPCM_PAY (wfd_lpcm_pay_get_type ())
G_DECLARE_FINAL_TYPE (WfdLpcmPay, wfd_lpcm_pay, WFD, LPCM_PAY, GstElement)

/* The elementary stream PID the WFD specification uses for audio. */
#define WFD_AUDIO_PID 0x1100

GstElement * wfd_lpcm_pay_new (const gchar *name);

void         wfd_lpcm_pay_install_pmt_fixup (GstElement *mpegtsmux);

G_END_DECLS
