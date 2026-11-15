// The AVC VDEnc frame the Tiger Lake VA plug-in builds uses the Kaby Lake (Gen9) VDEnc commands: VDENC_PIPE_MODE_SELECT,
// VDENC_DS_REF_SURFACE_STATE, VDENC_PIPE_BUF_ADDR_STATE and VDENC_WALKER_STATE have Gen9 lengths, the VDEnc surface states carry
// Gen9's NV12 code (Gen12 reads it as RGBA_10_10_10_2), and the frame size is read from Gen9's MFC registers. toGen12 rewrites one
// frame in place into what Intel's Gen12 AVC VDEnc path emits, with the command names and values of Intel's media driver:
// https://github.com/intel/media-driver/blob/1768cc6/media_driver/agnostic/gen12/hw/vdbox/mhw_vdbox_vdenc_hwcmd_g12_X.h
// https://github.com/intel/media-driver/blob/1768cc6/media_driver/agnostic/gen12/hw/vdbox/mhw_vdbox_vdenc_hwcmd_g12_X.cpp
// https://github.com/intel/media-driver/blob/1768cc6/media_driver/agnostic/gen12/hw/vdbox/mhw_vdbox_vdenc_g12_X.h
// https://github.com/intel/media-driver/blob/1768cc6/media_driver/agnostic/gen12/codec/hal/codechal_vdenc_avc_g12.cpp
// https://github.com/intel/media-driver/blob/1768cc6/media_driver/agnostic/gen12/hw/mhw_mmio_g12.h
// https://github.com/intel/media-driver/blob/master/media_driver/agnostic/gen12/hw/vdbox/mhw_vdbox_mfx_g12_X.cpp (AddMfxPipeModeSelectCmd)
// https://github.com/intel/media-driver/blob/master/media_driver/agnostic/common/codec/hal/codechal_encode_avc_base.cpp (super slices)
// Every dword the Gen9 commands share with Gen12 keeps its meaning and is copied; the grown commands get the Gen12 constructor
// defaults and the AVC values; MI_FORCE_WAKEUP (MFX power well), VDENC_CONTROL_STATE, the MFX_WAIT pair around
// MFX_PIPE_MODE_SELECT and a VDENC_WEIGHTSOFFSETS_STATE before each walker are inserted where Intel's frame has them.
// No allocation here: the caller passes a scratch area of n dwords. The stream is left untouched on any error.

#ifndef vdenc_g12_hpp
#define vdenc_g12_hpp

#include <stdint.h>
#include <string.h>

namespace VdencG12 {

enum : int {
	kErrParse = -1,   // a command not known here
	kErrShape = -2,   // not one Gen9 AVC VDEnc frame (missing, repeated or already Gen12-sized commands)
	kErrFormat = -3,  // a VDEnc surface format other than Gen9 NV12
	kErrRoom = -4,    // the grown frame does not fit
	kErrRefs = -5,    // a reference list refsOneOnOne cannot map (an L1 list, a gap, an empty frame store)
};

struct Info {
	uint32_t walkers, srms, inserted, width, l0;
};

static constexpr uint32_t kPipeModeG9 = 0x70800000;  // VDENC_PIPE_MODE_SELECT, 2 dwords (Gen12: 6)
static constexpr uint32_t kDsRefG9 = 0x70830004;     // VDENC_DS_REF_SURFACE_STATE, 6 (10)
static constexpr uint32_t kPipeBufG9 = 0x70840023;   // VDENC_PIPE_BUF_ADDR_STATE, 37 (71)
static constexpr uint32_t kWalkerG9 = 0x70870002;    // VDENC_WALKER_STATE, 4 (27)
static constexpr uint32_t kForceWakeup = 0x0e800000; // MI_FORCE_WAKEUP
static constexpr uint32_t kForceWakeupMfx = 0x03000200;  // MFX power well on, HEVC off, both masked
static constexpr uint32_t kMfxWait = 0x68000100;     // MFX_WAIT, MFX sync control: Gen12 waits before and after MFX_PIPE_MODE_SELECT
static constexpr uint32_t kWeightsOffsets = 0x70880001;  // VDENC_WEIGHTSOFFSETS_STATE (AVC), 3 dwords, sent per super slice
static constexpr uint32_t kWeightsDefaultL0 = 0x00010001;  // no weighted prediction: weights 1, offsets 0 for forward refs 0 and 1
static constexpr uint32_t kWeightsDefaultL2 = 0x00000001;  // and for forward ref 2

static inline uint32_t op(uint32_t d) { return d >> 16; }

// Length in dwords of the command whose first dword is d, 0 if unknown.
static inline uint32_t length(uint32_t d) {
	if ((d >> 29) == 0) {
		switch ((d >> 23) & 0x3f) {
			case 0x00: case 0x02: case 0x05: case 0x0a: return 1;  // MI_NOOP, MI_USER_INTERRUPT, MI_ARB_CHECK, MI_BATCH_BUFFER_END
			case 0x26: return (d & 0x3f) + 2;                       // MI_FLUSH_DW
			case 0x20: return (d & 0x3ff) + 2;                      // MI_STORE_DATA_IMM
			case 0x1a: case 0x1c: case 0x1d: case 0x22: case 0x24:  // MI_MATH, MI_SEMAPHORE_WAIT, MI_FORCE_WAKEUP, MI_LOAD_REGISTER_IMM,
			case 0x29: case 0x2a: case 0x2e: case 0x36:             // MI_STORE_REGISTER_MEM, _LOAD_REGISTER_MEM, _REG, MI_COPY_MEM_MEM,
				return (d & 0xff) + 2;                              // MI_CONDITIONAL_BATCH_BUFFER_END
			default: return 0;
		}
	}
	if ((d >> 29) == 3 && ((d >> 27) & 3) == 2) return (d & 0xfff) + 2;  // VDBox: MFX, VDEnc, VD
	if (d == kMfxWait) return 1;
	return 0;
}

// VDEnc surface DW3: Gen9 has the format in [31:28] and InterleaveChroma in [27], Gen12 a 5-bit format in [31:27].
// Gen9 NV12 = PLANAR_420_8 (4) with interleave = 0b01001, which Gen12 decodes as RGBA_10_10_10_2; Gen12 NV12 = 4.
static inline bool fixFormat(uint32_t &dw3) {
	if ((dw3 >> 27) == 9) { dw3 = (dw3 & 0x07ffffff) | (4u << 27); return true; }
	return (dw3 >> 27) == 4;
}

// cmd: the frame's commands, n dwords used, cap dwords writable; tmp: n dwords of scratch. Returns the new length or an error.
static inline int toGen12(uint32_t *cmd, uint32_t n, uint32_t cap, uint32_t *tmp, Info &info) {
	memset(&info, 0, sizeof(info));
	uint32_t pipeMode = 0, dsRef = 0, pipeBuf = 0, walkers = 0, mfxPipeMode = 0, grow = 0, len;
	for (uint32_t i = 0; i < n; i += len) {
		uint32_t d = cmd[i];
		len = length(d);
		if (len == 0 || i + len > n) return kErrParse;
		if (d == kPipeModeG9) { pipeMode++; grow += 4; }
		else if (d == kDsRefG9) { dsRef++; grow += 4; }
		else if (d == kPipeBufG9) { pipeBuf++; grow += 34; }
		else if (d == kWalkerG9) { walkers++; grow += 23 + 3; }
		else if (op(d) == 0x7080 || op(d) == 0x7083 || op(d) == 0x7084 || op(d) == 0x7087 || op(d) == 0x7088 || op(d) == 0x708b ||
			d == kMfxWait) return kErrShape;
		else if (op(d) == 0x7000) { mfxPipeMode++; grow += 2; }
		if (op(d) == 0x7081 && len >= 3) info.width = ((cmd[i + 2] >> 4) & 0x3fff) + 1;
		if ((op(d) == 0x7081 || op(d) == 0x7082 || op(d) == 0x7083) && len >= 4) {
			uint32_t dw3 = cmd[i + 3];
			if (!fixFormat(dw3)) return kErrFormat;
		}
	}
	if (pipeMode != 1 || dsRef != 1 || pipeBuf != 1 || mfxPipeMode != 1 || walkers == 0 || info.width == 0) return kErrShape;
	bool wake = cmd[0] != kForceWakeup;
	grow += 2 + (wake ? 2 : 0);
	if (n + grow > cap) return kErrRoom;

	memcpy(tmp, cmd, n * 4);
	uint32_t o = 0;
	if (wake) { cmd[o++] = kForceWakeup; cmd[o++] = kForceWakeupMfx; info.inserted++; }
	for (uint32_t i = 0; i < n; i += len) {
		uint32_t d = tmp[i];
		len = length(d);
		if (op(d) == 0x7000) {  // VDENC_CONTROL_STATE (VdencInitialization) before the MFX state, as Intel's Gen12 AVC frame
			cmd[o++] = 0x708b0000; cmd[o++] = 0x00000002; info.inserted++;
			cmd[o++] = kMfxWait;  // MFX_PIPE_MODE_SELECT between two MFX_WAITs (Gen12 AddMfxPipeModeSelectCmd)
			memcpy(cmd + o, tmp + i, len * 4); o += len;
			cmd[o++] = kMfxWait; info.inserted += 2;
			continue;
		}
		if (d == kPipeModeG9) {
			cmd[o++] = 0x70800004;
			// Apple's DW1 (AVC, TLB prefetch) on the Gen12 defaults (RGB channel selects, streaming buffer unsupported) and output range
			// control, as Intel sets it. Frame statistics stream-out stays off: its address (PIPE_BUF DW34-36) is never patched.
			cmd[o++] = tmp[i + 1] | 0x01200000 | (1u << 17);
			cmd[o++] = 0x002b030b & ~1u;                         // DW2 defaults, HME region prefetch off
			cmd[o++] = (0x04000303 & ~0x0f0f0000u) | (7u << 24);  // DW3 defaults, source prefetch offset 7, 1 vertical request (AVC)
			cmd[o++] = 0; cmd[o++] = 0;
			continue;
		}
		if (op(d) == 0x7081 || op(d) == 0x7082) {  // VDENC_SRC / REF_SURFACE_STATE: same length, Gen12 format code
			memcpy(cmd + o, tmp + i, len * 4); fixFormat(cmd[o + 3]); o += len;
			continue;
		}
		if (d == kDsRefG9) {
			cmd[o++] = 0x70830008;
			memcpy(cmd + o, tmp + i + 1, 5 * 4); fixFormat(cmd[o + 2]); o += 5;
			cmd[o++] = 0; cmd[o++] = 3; cmd[o++] = 0; cmd[o++] = 0;  // second (8x, HEVC) surface: Gen12 defaults
			continue;
		}
		if (d == kPipeBufG9) {
			cmd[o++] = 0x70840045;
			memcpy(cmd + o, tmp + i + 1, 36 * 4); o += 36;  // DW1-36: same fields on Gen12 (the kernel's patches included)
			memset(cmd + o, 0, 34 * 4);
			cmd[o + (61 - 37)] = 0xc0;                      // DW61 weights histogram stream-out offset (3 cache lines), as Intel
			o += 34;                                        // DW37-70: HEVC / VP9 buffers, 0 for AVC
			continue;
		}
		if (d == kWalkerG9) {
			cmd[o++] = kWeightsOffsets; cmd[o++] = kWeightsDefaultL0; cmd[o++] = kWeightsDefaultL2; info.inserted++;
			cmd[o++] = 0x70870019;
			memcpy(cmd + o, tmp + i + 1, 3 * 4); o += 3;    // DW1-3: MB start, next slice start, luma log2 weight denominator
			memset(cmd + o, 0, 23 * 4);
			cmd[o + (5 - 4)] = (info.width - 1) & 0xffff;   // DW5 TileWidth = frame width - 1 (Gen12 AVC)
			cmd[o + (14 - 4)] = 0x3f400000;                 // Gen12 defaults
			cmd[o + (16 - 4)] = 0x003f3f3f;
			o += 23; info.walkers++;
			continue;
		}
		memcpy(cmd + o, tmp + i, len * 4);
		if ((d >> 29) == 0 && ((d >> 23) & 0x3f) == 0x24 && (cmd[o + 1] & 0xfffff000) == 0x12000) {
			cmd[o + 1] += 0x1c0000 - 0x12000;  // MI_STORE_REGISTER_MEM: Gen9 VCS0 MFC registers (0x12xxx) -> Gen12 (0x1C0xxx)
			info.srms++;
		}
		o += len;
	}
	return static_cast<int>(o);
}

// Gen12 AVC VDEnc maps the reference index one on one onto the MFX frame stores: Intel's Gen12 driver puts VDEnc reference i at
// MFX_PIPE_BUF_ADDR_STATE Refpicbaseaddr[2i] and makes MFX_AVC_REF_IDX_STATE L0[i] name frame store 2i (codechal_vdenc_avc_g12.cpp
// "One Gen12, avc vdenc ref index need to be one on one mapping"; mhw_vdbox_mfx_g12_X.cpp AddMfxPipeBufAddrCmd, step 2;
// mhw_vdbox_mfx_generic.h AddMfxAvcRefIdx, oneOnOneMapping). The Gen9 frame lists the whole DPB in frame-store order and points
// L0[0] at frame n-1's store, from which Gen12's PAK predicts another picture (n-2 for stores 2 and 3). Runs on a converted frame:
// L0[i]'s picture (and its compression bits) moves to Refpicbaseaddr[2i], L0[i] names store 2i (field / long-term bits kept),
// the other slots are cleared. Returns the number of L0 entries (0 for an I frame) or kErrParse / kErrRefs, the frame untouched.
static inline int refsOneOnOne(uint32_t *cmd, uint32_t n) {
	uint32_t pipeBuf = UINT32_MAX, l0 = UINT32_MAX, len;
	for (uint32_t i = 0; i < n; i += len) {
		uint32_t d = cmd[i];
		len = length(d);
		if (len == 0 || i + len > n) return kErrParse;
		if (op(d) == 0x7002) { if (len != 68 || pipeBuf != UINT32_MAX) return kErrRefs; pipeBuf = i; }
		if (op(d) == 0x7104) { if (len != 10 || (cmd[i + 1] & 1) || l0 != UINT32_MAX) return kErrRefs; l0 = i; }
	}
	if (l0 == UINT32_MAX) return 0;
	if (pipeBuf == UINT32_MAX) return kErrRefs;
	uint8_t e[32];
	memcpy(e, cmd + l0 + 2, sizeof(e));
	uint32_t used = 0;
	while (used < 32 && !(e[used] & 0x80)) used++;
	for (uint32_t i = used; i < 32; i++) if (e[i] != 0x80) return kErrRefs;
	if (used == 0 || used > 8) return kErrRefs;
	uint32_t old[32], ref[32] = {}, comp = cmd[pipeBuf + 61], newComp = 0;
	memcpy(old, cmd + pipeBuf + 19, sizeof(old));
	for (uint32_t i = 0; i < used; i++) {
		uint32_t fs = (e[i] >> 1) & 0xf, to = 2 * i;
		if (old[2 * fs] == 0 && old[2 * fs + 1] == 0) return kErrRefs;
		ref[2 * to] = old[2 * fs]; ref[2 * to + 1] = old[2 * fs + 1];
		newComp |= ((comp >> (2 * fs)) & 3u) << (2 * to);
		e[i] = static_cast<uint8_t>((e[i] & 0x61) | (to << 1));
	}
	memcpy(cmd + pipeBuf + 19, ref, sizeof(ref));
	cmd[pipeBuf + 61] = newComp;
	memcpy(cmd + l0 + 2, e, sizeof(e));
	return static_cast<int>(used);
}

}  // namespace VdencG12

#endif /* vdenc_g12_hpp */
