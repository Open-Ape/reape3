#pragma once

// Standing minimal IOP responder for the SIF command channel.
//
// This runtime is an EE-only HLE of the PS2; there is no IOP CPU. On real
// hardware the IOP participates in the SIF handshake by sending *inbound*
// command packets to the EE, which the EE receives on DMAC channel 5 (SIF0)
// and dispatches through its own SifCmdIntHandler. Because nothing here ever
// produced such a packet, the guest's SifInitRpc (0x4390a0) spun forever at
// 0x4391f8 waiting on sreg[0] - a flag only the IOP can set.
//
// This component models the IOP's side of that channel: it observes the
// outbound SIF command packets the EE DMAs out (via sceSifSetDma), keeps
// standing state about the handshake, and queues the inbound packets a real
// IOP would have sent back. The queued packets are written into the EE's own
// SIF0 receive buffer so the guest's real SifCmdIntHandler and its real
// command handlers execute - no host-side shortcut writes guest state that
// guest code owns.
//
// See docs/investigation_sif_rpc_ids_and_stall_root_cause.md for the raw-ELF
// proof of the guest-side structures referenced here.

#include <cstdint>

namespace ps2x_iop_responder
{
    // SIF command IDs. System commands carry bit 31; the low bits index the
    // guest's sys_cmd_handlers table.
    constexpr uint32_t kSifCmdChangeSaddr = 0x80000000u;
    constexpr uint32_t kSifCmdSetSreg = 0x80000001u;
    constexpr uint32_t kSifCmdInitCmd = 0x80000002u;
    constexpr uint32_t kSifCmdResetCmd = 0x80000003u;
    constexpr uint32_t kSifCmdRpcEnd = 0x80000008u;
    constexpr uint32_t kSifCmdRpcBind = 0x80000009u;
    constexpr uint32_t kSifCmdRpcCall = 0x8000000Au;
    constexpr uint32_t kSifCmdRpcRdata = 0x8000000Cu;

    // Guest address of the EE's _sif_cmd_data structure, proven by raw-ELF
    // analysis of SifInitCmd (0x438940). Field +0x00 holds the SIF0 receive
    // packet buffer pointer that SifCmdIntHandler reads.
    constexpr uint32_t kGuestSifCmdData = 0x0076A518u;
    constexpr uint32_t kSifCmdDataPktBufOffset = 0x00u;

    // SIF RPC packet layout, derived from the guest's own senders/handlers:
    //   SifBindRpc          0x439848
    //   SifCallRpc          0x439a28
    //   SifRpcGetOtherData  0x439580
    //   _request_end        0x4393a0  (the EE's inbound RPC_END handler)
    // All RPC packets share the 16-byte SifCmdHeader, then:
    constexpr uint32_t kRpcPktSelf = 0x14u;      // packet echoes its own address
    constexpr uint32_t kRpcPktRpcId = 0x18u;     // packet id
    constexpr uint32_t kRpcPktClient = 0x1Cu;    // EE-side SifRpcClientData_t*
    // BIND request: +0x20 = sid.   CALL request: +0x20 = rpc_number,
    // +0x24 = send size, +0x28 = recv buffer, +0x2c = recv size, +0x34 = server.
    constexpr uint32_t kRpcBindSid = 0x20u;
    constexpr uint32_t kRpcCallNumber = 0x20u;
    constexpr uint32_t kRpcCallSendSize = 0x24u;
    constexpr uint32_t kRpcCallRecvBuf = 0x28u;
    constexpr uint32_t kRpcCallRecvSize = 0x2Cu;
    constexpr uint32_t kRpcCallServer = 0x34u;
    // RPC_END reply: +0x1c = client, +0x20 = rec_id (which request finished),
    // +0x24 = server, +0x28 = buff. _request_end stores server/buff into the
    // client, then iSignalSema(client->sema_id) to release the blocked caller.
    constexpr uint32_t kRpcEndRecId = 0x20u;
    constexpr uint32_t kRpcEndServer = 0x24u;
    constexpr uint32_t kRpcEndBuff = 0x28u;

    // SET_SREG packet payload: index at +0x10, value at +0x14 (24-byte packet).
    // Used in both directions - the EE sends these to configure the IOP, and the
    // IOP sends them back to report results.
    constexpr uint32_t kSetSregIndex = 0x10u;
    constexpr uint32_t kSetSregValue = 0x14u;
    constexpr uint32_t kSregCount = 32u;

    // The file3.irx ("file" v1.05) handshake, decoded from both binaries.
    //
    // FileControl_default::initializeSifCmd (guest 0x001DD170) sends the IOP
    // sregs 25..31: 25 = DATA.BIN LSN, 26 = file index address, 27/28 = SIF
    // cids, 29 = ring-buffer bytes, 30 = count of 4 KiB sector units, 31 = go.
    //
    // file3's worker thread then allocates ONE block of
    //     sreg29 + (sreg30 << 12) + 1080
    // and replies SET_SREG(30, block + 1080) followed by SET_SREG(31, 1).
    // Value 30 is the IOP-side base of the command ring buffer; the EE uses it
    // purely for address translation (iopBase + (ptr - eeBase)) and never
    // dereferences it - but the translated address becomes a SIF DMA
    // destination, and this runtime implements SIF DMA as a guest-to-guest
    // copy, so it must be real writable guest memory.
    //
    // A zero in sreg30 is file3's own allocation-failure signal, which the
    // guest treats as fatal at 0x1DD358 - so never answer with zero.
    // The file server's command ring. See docs/spec_file3_ring_protocol.md.
    //
    // EE->IOP ring record: +0x00 total size (16-byte aligned), +0x04 opcode,
    // +0x08 EE address of the 16-byte request record, +0x0C request id,
    // +0x10.. opcode-specific args.
    constexpr uint32_t kRingRecSize = 0x00u;
    constexpr uint32_t kRingRecOpcode = 0x04u;
    constexpr uint32_t kRingRecEeRecord = 0x08u;
    constexpr uint32_t kRingRecReqId = 0x0Cu;
    constexpr uint32_t kRingRecArgs = 0x10u;
    constexpr uint32_t kRingRecName = 0x20u;

    enum FileOpcode : uint32_t
    {
        kFileOpPad = 0u,
        kFileOpVersion = 1u,
        kFileOpNop = 2u,
        kFileOpOpen = 3u,
        kFileOpClose = 4u,
        kFileOpRead = 7u,
        kFileOpGetStat = 9u,
        kFileOpGetDir = 10u,
        kFileOpLoad = 11u,
        kFileOpMax = 13u,
    };

    // IOP->EE notification packet. psize 48, or 112 for GETSTAT.
    constexpr uint32_t kNotifyOpcode = 0x14u;
    constexpr uint32_t kNotifyEeRecord = 0x18u;
    constexpr uint32_t kNotifyReqId = 0x1Cu;
    constexpr uint32_t kNotifyResult = 0x20u;
    constexpr uint32_t kNotifyConsumePtr = 0x24u;
    constexpr uint32_t kNotifyComplete = 0x28u;
    constexpr uint32_t kNotifyStatDest = 0x2Cu;
    constexpr uint32_t kNotifyBytes = 48u;

    // sregs 27/28 carry the cids: 27 = IOP->EE notifications, 28 = the cid the
    // IOP (us) must handle for EE->IOP commands.
    constexpr uint32_t kFileSregNotifyCid = 27u;
    constexpr uint32_t kFileSregHandlerCid = 28u;

    // File server mode. Off by default. PS2X_IOP_FILESERVER=1 enables VFI
    // GETSTAT and LOAD from DATA.BIN beside the ELF (or PS2X_DATA_BIN).
    // Unsupported operations return an error. Other RPC services still require
    // separate implementations; PS2X_IOP_RPC_PROBE is diagnostic only.
    bool fileServerEnabled();

    constexpr uint32_t kFileSregRingSize = 29u;
    constexpr uint32_t kFileSregUnitCount = 30u;
    constexpr uint32_t kFileSregGo = 31u;
    constexpr uint32_t kFileSregRingBase = 30u;
    constexpr uint32_t kFileCtxHeaderBytes = 1080u;

    // Provided by SIF.cpp: allocate from the runtime's modelled IOP heap
    // (kIopHeapBase..kIopHeapLimit). Returns 0 on failure.
    uint32_t allocateIopHeapBlock(uint32_t size);

    // Synthetic IOP-side server handles. The EE never dereferences these - it
    // only stores the value and echoes it back in the CALL packet - so they do
    // not need to be real guest addresses, and a clearly non-RAM base makes
    // them obvious in traces.
    constexpr uint32_t kSyntheticServerBase = 0x1D000000u;

    // Drop all standing state. Call alongside the runtime's other SIF resets.
    void reset();

    // Inspect a multi-descriptor outbound SIF DMA. SifSendCmd with a bulk
    // payload emits TWO descriptors: [0] carries the payload to its destination
    // and [last] carries the 16-byte command packet. The cid therefore lives on
    // one descriptor while the payload destination lives on another, so the
    // file-server ring can only be located by looking at both together.
    // pktSrc is the packet descriptor's source; bulkDest/bulkSize describe the
    // payload descriptor.
    void observeOutboundBulk(const uint8_t *rdram,
                             uint32_t pktSrc,
                             uint32_t bulkDest,
                             uint32_t bulkSize);

    // Inspect one outbound SIF DMA transfer. If it carries a SIF command
    // packet the IOP would answer, the reply is queued.
    // Inspect one outbound SIF DMA transfer. `dest` is the transfer's
    // destination (an IOP-space address for command traffic) and is needed to
    // locate what the EE just wrote into the file server's command ring.
    void observeOutboundTransfer(const uint8_t *rdram,
                                 uint32_t src,
                                 uint32_t dest,
                                 uint32_t size);

    // Write the next queued inbound packet into the EE's SIF0 receive buffer.
    // Returns true if a packet was staged, in which case the caller must
    // dispatch a DMAC channel 5 interrupt so the guest consumes it. The guest
    // handler consumes exactly one packet per interrupt, so callers should
    // loop: stage, dispatch, repeat.
    bool stageNextInboundPacket(uint8_t *rdram);

    // After dispatching the SIF0 interrupt for a staged packet, report whether
    // the guest actually consumed it. The guest's SifCmdIntHandler clears the
    // psize byte at the head of the receive buffer as its first action after
    // accepting a packet, so a non-zero byte means the handler never ran (or
    // bailed before accepting).
    void reportConsumption(const uint8_t *rdram);

    // Master switch. Set PS2X_IOP_RESPONDER=0 in the environment to disable
    // delivery without rebuilding; useful for A/B isolating its effects.
    bool enabled();

    // DIAGNOSTIC PROBE - off by default, enable with PS2X_IOP_RPC_PROBE=1.
    //
    // Answers EVERY outbound RPC_CALL and RPC_RDATA generically: zero the
    // caller's receive buffer and reply RPC_END so the blocked caller wakes.
    // The guest then proceeds on FABRICATED DATA - every service reports
    // success and returns zeroes. It will very likely misbehave or crash.
    //
    // That is the point. Each unmodelled RPC service otherwise costs a full
    // rebuild just to discover what the NEXT blocker is; this maps the whole
    // remaining chain in one run. It is a measuring instrument, never a fix -
    // real services must still be modelled or stubbed individually.
    bool probeEnabled();

    // Diagnostics.
    bool hasPendingInbound();
    uint32_t deliveredPacketCount();
}
