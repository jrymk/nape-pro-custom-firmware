#pragma once
#include "service.h"

/* Owned by the maintenance worker. A transport identity and protocol session
 * jointly own the shared configuration staging buffer. Read-only diagnostics
 * never acquire or extend that ownership. */
enum command_transport { COMMAND_USB, COMMAND_BLE, COMMAND_RECEIVER };
struct config_editor {
  bool active;
  enum command_transport transport;
  uint32_t link, session, touched;
};
static inline bool config_inspect(uint8_t op) {
  return op == INFO || op == 0x30;
}
static inline bool config_editor_allows(const struct config_editor *editor,
                                        enum command_transport transport,
                                        uint32_t link, const struct packet *p) {
  return !editor->active || config_inspect(p->op) ||
         (editor->transport == transport && editor->link == link &&
          editor->session == p->session);
}
static inline void config_editor_record(struct config_editor *editor,
                                        enum command_transport transport,
                                        uint32_t link, const struct packet *p,
                                        bool active, uint32_t now) {
  if (!config_inspect(p->op) && p->op != 0x31)
    *editor = (struct config_editor){active, transport, link, p->session, now};
}
static inline bool config_editor_expired(const struct config_editor *editor,
                                         uint32_t now) {
  return editor->active && (uint32_t)(now - editor->touched) >= 15000u;
}
