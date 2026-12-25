#include "vmx.h"
#include "hv.h"

/* Milestone 3 seam: full Nested VT-x replaces this file without touching vmx.c. */

int nested_handle_vmx_exit(HV_VCPU *vcpu, GUEST_REGS *regs, uint32_t exit_reason) {
    (void)vcpu;
    (void)regs;
    (void)exit_reason;
    uint32_t info = INTR_INFO_VECTOR_UD | INTR_INFO_TYPE_HW_EXCEP | INTR_INFO_VALID;
    vmcs_write(VMCS_VM_ENTRY_INTR_INFO_FIELD, info);
    return VMEXIT_RESUME;
}

bool nested_read_vmx_msr(HV_VCPU *vcpu, uint32_t msr, uint64_t *val_out) {
    (void)vcpu;
    (void)msr;
    (void)val_out;
    return false;
}

bool nested_write_feature_control(HV_VCPU *vcpu, uint64_t val) {
    (void)vcpu;
    (void)val;
    return false;
}
