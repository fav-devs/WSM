// Shim of macOS <bsm/audit.h> for the Linux syntax check (tests/guest/check_objc.sh): only what WSM uses.
#pragma once
#include <stdint.h>
typedef uint32_t au_asid_t;
typedef struct { uint32_t at_port; uint32_t at_type; uint32_t at_addr[4]; } au_tid_addr_t;
typedef struct { uint32_t am_success, am_failure; } au_mask_t;
typedef struct auditinfo_addr {
    uint32_t ai_auid;
    au_mask_t ai_mask;
    au_tid_addr_t ai_termid;
    au_asid_t ai_asid;
    uint64_t ai_flags;
} auditinfo_addr_t;
int getaudit_addr(auditinfo_addr_t *, int);
