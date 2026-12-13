/*
 * --------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <p-sam@d3vs.net>, <natinusala@gmail.com>, <m4x@m4xw.net>
 * wrote the original sys-clk IPC server this is based on. As long as you
 * retain this notice you can do whatever you want with this stuff. If you
 * meet any of them some day, and you think this stuff is worth it, you can
 * buy them a beer in return.
 * --------------------------------------------------------------------------
 */
#include "ipc_server.h"
#include <stdio.h>
#include <string.h>

#define NCM_IPC_TLS_BUFFER_SIZE 0x100u
#define NCM_IPC_TRACE_MAX_BYTES (64u * 1024u)
#define NCM_IPC_TRACE_PATH "sdmc:/config/netease-switch/ipc.log"

typedef struct NcmIpcRawHeader {
  uint64_t magic;
  union { uint64_t command_id; uint64_t result; };
} NcmIpcRawHeader;

static FILE *g_trace_file;
static size_t g_trace_bytes;
static Result g_trace_last_result;
static char g_trace_last_stage[24];

static void traceClose(void) {
  if (!g_trace_file) return;
  fclose(g_trace_file); g_trace_file = NULL;
}
static void traceWrite(const char *line, size_t size) {
  if (!g_trace_file || size > NCM_IPC_TRACE_MAX_BYTES - g_trace_bytes) return;
  const size_t n = fwrite(line, 1, size, g_trace_file);
  g_trace_bytes += n;
  if (n != size || fflush(g_trace_file) != 0) traceClose();
}
static void traceOpen(void) {
  traceClose();
  g_trace_bytes = 0; g_trace_last_result = 0; g_trace_last_stage[0] = 0;
  g_trace_file = fopen(NCM_IPC_TRACE_PATH, "w");
  traceWrite("start\n", 6);
}
static void traceResult(const char *stage, Result result) {
  if (!g_trace_file || (R_SUCCEEDED(result) && strcmp(stage, "reply") == 0)) return;
  if (R_FAILED(result) && result == g_trace_last_result && strcmp(stage, g_trace_last_stage) == 0) return;
  char line[64];
  const int n = snprintf(line, sizeof(line), "%s 0x%08X\n", stage, result);
  if (n < 0 || (size_t)n >= sizeof(line)) return;
  traceWrite(line, (size_t)n);
  g_trace_last_result = result;
  snprintf(g_trace_last_stage, sizeof(g_trace_last_stage), "%s", stage);
}
static void clearMessageBuffer(void) { memset(armGetTls(), 0, NCM_IPC_TLS_BUFFER_SIZE); }

static Result removeSession(NcmIpcServer *s, uint32_t idx) {
  if (idx == 0 || idx >= s->handle_count) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
  svcCloseHandle(s->handles[idx]);
  for (uint32_t i = idx; i + 1 < s->handle_count; ++i) s->handles[i] = s->handles[i + 1];
  --s->handle_count;
  return 0;
}

Result ncmIpcServerInitialize(NcmIpcServer *s, const char *name, uint32_t max_sessions) {
  if (!s || !name || max_sessions < 1 || max_sessions > MAX_WAIT_OBJECTS - 1)
    return MAKERESULT(Module_Libnx, LibnxError_BadInput);
  memset(s, 0, sizeof(*s));
  traceOpen();
  s->service_name = smEncodeName(name);
  s->max_handles = max_sessions + 1;
  Result rc = smRegisterServiceCmif(&s->handles[0], s->service_name, false, (int32_t)max_sessions);
  if (R_SUCCEEDED(rc)) s->handle_count = 1;
  traceResult("sm-register", rc);
  return rc;
}

Result ncmIpcServerExit(NcmIpcServer *s) {
  if (!s) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
  const Result rc = smUnregisterServiceCmif(s->service_name);
  for (uint32_t i = 0; i < s->handle_count; ++i) svcCloseHandle(s->handles[i]);
  s->handle_count = 0;
  traceResult("sm-unregister", rc);
  traceClose();
  return rc;
}

static Result parseRequest(NcmIpcServerRequest *req) {
  void *tls = armGetTls();
  HipcHeader wire; memcpy(&wire, tls, sizeof(wire));
  memset(&req->hipc, 0, sizeof(req->hipc));
  req->command_id = 0; req->data = NULL; req->data_size = 0;
  if (wire.has_special_header) {
    HipcSpecialHeader sp; memcpy(&sp, (const uint8_t *)tls + sizeof(wire), sizeof(sp));
    size_t off = sizeof(wire) + sizeof(sp) + (sp.send_pid ? sizeof(uint64_t) : 0);
    const uint32_t cnt = sp.num_copy_handles + sp.num_move_handles;
    for (uint32_t i = 0; i < cnt && off + sizeof(Handle) <= NCM_IPC_TLS_BUFFER_SIZE; ++i, off += sizeof(Handle)) {
      Handle h; memcpy(&h, (const uint8_t *)tls + off, sizeof(h)); svcCloseHandle(h);
    }
    return MAKERESULT(Module_Libnx, LibnxError_BadInput);
  }
  const size_t raw = wire.num_data_words * sizeof(uint32_t);
  if (wire.num_send_statics || wire.num_send_buffers || wire.num_recv_buffers ||
      wire.num_exch_buffers || wire.recv_static_mode || raw > NCM_IPC_TLS_BUFFER_SIZE - sizeof(wire))
    return MAKERESULT(Module_Libnx, LibnxError_BadInput);
  req->hipc = hipcParseRequest(tls);
  if (req->hipc.meta.type != CmifCommandType_Request && req->hipc.meta.type != CmifCommandType_Control) return 0;
  if (raw < 0x10u + sizeof(NcmIpcRawHeader)) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
  const NcmIpcRawHeader *hdr = (const NcmIpcRawHeader *)cmifGetAlignedDataStart(req->hipc.data.data_words, tls);
  if (hdr->magic != CMIF_IN_HEADER_MAGIC || hdr->command_id > UINT32_MAX)
    return MAKERESULT(Module_Libnx, LibnxError_BadInput);
  req->command_id = (uint32_t)hdr->command_id;
  if (raw > 0x10u + sizeof(*hdr)) { req->data = hdr + 1; req->data_size = raw - 0x10u - sizeof(*hdr); }
  return 0;
}

static void prepareResponse(Result rc, const void *data, size_t size) {
  void *tls = armGetTls();
  clearMessageBuffer();
  HipcRequest hipc = hipcMakeRequestInline(tls, .type = CmifCommandType_Request,
      .num_data_words = (0x10u + sizeof(NcmIpcRawHeader) + size + 3u) / 4u);
  NcmIpcRawHeader *hdr = (NcmIpcRawHeader *)cmifGetAlignedDataStart(hipc.data_words, tls);
  hdr->magic = CMIF_OUT_HEADER_MAGIC;
  hdr->result = rc;
  if (R_SUCCEEDED(rc) && size) memcpy(hdr + 1, data, size);
}

static Result acceptSession(NcmIpcServer *s) {
  Handle sess = INVALID_HANDLE;
  Result rc = svcAcceptSession(&sess, s->handles[0]);
  if (R_SUCCEEDED(rc)) {
    if (s->handle_count >= s->max_handles) { svcCloseHandle(sess); rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory); }
    else s->handles[s->handle_count++] = sess;
  }
  traceResult("accept", rc);
  return rc;
}

static Result processSession(NcmIpcServer *s, NcmIpcServerHandler handler, void *ctx, uint32_t idx) {
  s32 unused = -1;
  NcmIpcServerRequest req;
  size_t out_sz = 0;
  uint8_t out[NCM_IPC_RESPONSE_MAX_DATA_SIZE] = {0};
  bool close_sess = false;
  clearMessageBuffer();
  Result rc = svcReplyAndReceive(&unused, &s->handles[idx], 1, 0, UINT64_MAX);
  if (R_FAILED(rc)) traceResult("receive", rc);
  else if (R_FAILED(rc = parseRequest(&req))) traceResult("parse", rc);
  if (R_SUCCEEDED(rc)) {
    if (req.hipc.meta.type == CmifCommandType_Request) {
      Result cmd_rc = handler(ctx, &req, out, &out_sz);
      if (out_sz > sizeof(out)) { out_sz = 0; cmd_rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory); }
      prepareResponse(cmd_rc, out, out_sz);
    } else if (req.hipc.meta.type == CmifCommandType_Control && req.command_id == 3u) {
      const uint16_t ptr_sz = 0; prepareResponse(0, &ptr_sz, sizeof(ptr_sz));
    } else if (req.hipc.meta.type == CmifCommandType_Close) {
      prepareResponse(0, NULL, 0); close_sess = true;
    } else {
      prepareResponse(MAKERESULT(Module_Libnx, LibnxError_BadInput), NULL, 0);
    }
    rc = svcReplyAndReceive(&unused, &s->handles[idx], 0, s->handles[idx], 0);
    if (rc == KERNELRESULT(TimedOut)) rc = 0;
    traceResult("reply", rc);
  }
  if (R_FAILED(rc) || close_sess) removeSession(s, idx);
  return rc;
}

Result ncmIpcServerProcess(NcmIpcServer *s, NcmIpcServerHandler handler, void *ctx) {
  if (!s || !handler || !s->handle_count) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
  s32 idx = -1;
  Result rc = svcWaitSynchronization(&idx, s->handles, s->handle_count, UINT64_MAX);
  if (R_FAILED(rc)) return rc;
  if (idx < 0 || (uint32_t)idx >= s->handle_count) return MAKERESULT(Module_Libnx, LibnxError_NotFound);
  return idx == 0 ? acceptSession(s) : processSession(s, handler, ctx, (uint32_t)idx);
}
