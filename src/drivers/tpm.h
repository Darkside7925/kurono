#ifndef KURONO_DRIVERS_TPM_H
#define KURONO_DRIVERS_TPM_H

#include "../kernel/types.h"


namespace TPM {

    static const uint64_t TPM_TIS_BASE     = 0xFED40000ULL;
    static const uint16_t TPM_MAX_CMD_SIZE = 4096;

    enum Result : uint32_t {
        TPM_RC_SUCCESS         = 0x000,
        TPM_RC_FAILURE         = 0x101,
        TPM_RC_NOT_PRESENT     = 0x901,
        TPM_RC_TIMEOUT         = 0x902,
        TPM_RC_BAD_REQUEST     = 0x903,
    };

    enum Algorithm : uint16_t {
        TPM_ALG_SHA1   = 0x0004,
        TPM_ALG_SHA256 = 0x000B,
        TPM_ALG_SHA384 = 0x000C,
        TPM_ALG_SHA512 = 0x000D,
    };

    struct DeviceInfo {
        bool     present;
        uint16_t vendor_id;
        uint16_t device_id;
        uint8_t  revision;
        uint32_t manufacturer;     // ASCII
        uint32_t firmware_v1;
        uint32_t firmware_v2;
        bool     v2_capable;       // false means TPM 1.2.
    };

    // Probe MMIO interface, request locality 0, fill DeviceInfo.  Safe
    // to call even when no TPM is present - sets present=false.
    bool   Init();
    const  DeviceInfo* Info();

    // Raw command interface.  cmd_buf must contain a valid TPM2_*
    // header per TCG spec; resp_buf receives the response.  Returns the
    // response code (TPM_RC_SUCCESS on success).
    Result SubmitCommand(const unsigned char* cmd_buf, uint32_t cmd_len,
                         unsigned char* resp_buf, uint32_t* resp_len);

    // PCR ops (high-level helpers).
    Result PcrRead(uint32_t pcr_index, Algorithm alg,
                   unsigned char* digest_out, uint32_t* digest_len);
    Result PcrExtend(uint32_t pcr_index, Algorithm alg,
                     const unsigned char* digest_in, uint32_t digest_len);

    // RNG: pull `bytes` of entropy from the TPM into `out`.
    Result GetRandom(unsigned char* out, uint32_t bytes);
}

#endif
