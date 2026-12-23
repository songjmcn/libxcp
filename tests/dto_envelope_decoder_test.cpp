/**
 * @file dto_envelope_decoder_test.cpp
 * @brief DtoEnvelopeDecoder 四种识别模式、计数器/时间戳切分与畸形帧防御的单元测试。
 *
 * 依据 code-plan/libxcp_测量子系统代码增长计划.md §5.1 / §6（v0.2）。
 * 覆盖：
 *  - Absolute（绝对 ODT 号）
 *  - RelativeByte（PID + DAQ(BYTE)，2 字节）
 *  - RelativeWord（PID + DAQ(WORD)，3 字节）
 *  - RelativeWordAligned（PID + FILL + DAQ(WORD)，4 字节；FILL 取值自由）
 *  - counter / timestamp 尾段切分与位宽合法性（含 CTR 取代 FILL）
 *  - 会话字节序（Intel/Motorola）对 DAQ 字段与时间戳的影响
 *  - pid_off / 短帧 / 识别字段非法 → MalformedPacket
 *  - 时间戳位宽非法 → UnsupportedFeature
 */

#include "libxcp/daq/dto_envelope_decoder.hpp"

#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

#include "libxcp/protocol_types.hpp"
#include "libxcp/xcp_error.hpp"

namespace calmcar::xcp {
namespace {

/// @brief 构造测试用字节序列
Bytes BytesOf(std::initializer_list<std::uint8_t> init) { return Bytes(init); }

// --------------------------------------------------------------------------
// Absolute 模式
// --------------------------------------------------------------------------

TEST(DtoEnvelopeDecoder, AbsoluteParsesAbsoluteOdtAndPayload) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::Absolute;
    layout.header_bytes = 1;

    const auto dto = BytesOf({0x07, 0xDE, 0xAD, 0xBE});
    const DtoEnvelope env = decoder.Decode(dto, layout);

    EXPECT_EQ(env.identity.daq_list, 0U);  // Absolute 由调用方路由补充
    EXPECT_EQ(env.identity.odt, 0x07U);
    EXPECT_FALSE(env.counter.has_value());
    EXPECT_FALSE(env.raw_timestamp.has_value());
    ASSERT_EQ(env.payload.size(), 3U);
    EXPECT_EQ(env.payload[0], 0xDE);
    EXPECT_EQ(env.payload[1], 0xAD);
    EXPECT_EQ(env.payload[2], 0xBE);
}

TEST(DtoEnvelopeDecoder, AbsolutePidUsesFirstPidAndRejectsEarlierPid) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::Absolute;
    layout.first_odt = 0x20;
    layout.header_bytes = 1;

    const auto dto = BytesOf({0x22, 0xDE, 0xAD});
    const DtoEnvelope env = decoder.Decode(dto, layout);
    EXPECT_EQ(env.identity.odt, 2U);
    ASSERT_EQ(env.payload.size(), 2U);
    EXPECT_THROW((void)decoder.Decode(BytesOf({0x1F, 0xDE}), layout), XcpException);
}

// --------------------------------------------------------------------------
// RelativeByte / RelativeWord / RelativeWordAligned
// 原始 PDF 第 95-96 页 Figure 51/52/53：识别字段恒为 PID（相对 ODT）在前，
// DAQ 字段在后；FILL 仅用于对齐且取值自由。
// --------------------------------------------------------------------------

TEST(DtoEnvelopeDecoder, RelativeByteLayoutIsPidThenDaqByte) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::RelativeByte;
    layout.first_odt = 0x10;
    layout.header_bytes = 2;  // [PID(relODT)][DAQ(BYTE)]

    const auto dto = BytesOf({0x02, 0x0B, 0x10, 0x20});
    const DtoEnvelope env = decoder.Decode(dto, layout);

    EXPECT_EQ(env.identity.daq_list, 0x0BU);     // DAQ 在 byte1
    EXPECT_EQ(env.identity.odt, 0x10U + 0x02U);  // PID 在 byte0
    ASSERT_EQ(env.payload.size(), 2U);
    EXPECT_EQ(env.payload[0], 0x10);
    EXPECT_EQ(env.payload[1], 0x20);
}

TEST(DtoEnvelopeDecoder, RelativeWordAlignedAcceptsAnyFillValue) {
    // 规范只说 "an extra FILL byte"，不约束其取值。旧实现把 0xAA 当强制标志
    // 校验，会拒绝任何使用其它填充值的合规 Slave。
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type =
        IdentificationFieldType::RelativeWordAligned;
    layout.first_odt = 0x10;
    layout.header_bytes = 4;

    const auto with_aa = BytesOf({0x02, 0xAA, 0x0B, 0x00, 0x77});
    const auto with_zero = BytesOf({0x02, 0x00, 0x0B, 0x00, 0x77});
    const auto with_ff = BytesOf({0x02, 0xFF, 0x0B, 0x00, 0x77});

    for (const auto* frame : {&with_aa, &with_zero, &with_ff}) {
        const DtoEnvelope env = decoder.Decode(*frame, layout);
        EXPECT_EQ(env.identity.daq_list, 0x000BU);
        EXPECT_EQ(env.identity.odt, 0x12U);
        ASSERT_EQ(env.payload.size(), 1U);
        EXPECT_EQ(env.payload[0], 0x77);
    }
}

// --------------------------------------------------------------------------
// RelativeWord / RelativeWordAligned
// --------------------------------------------------------------------------

TEST(DtoEnvelopeDecoder, RelativeWordLayoutIsPidThenDaqWord) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::RelativeWord;
    layout.first_odt = 0x30;
    layout.header_bytes = 3;  // [PID(relODT)][DAQ(WORD)]

    // PID(relODT)=0x02，DAQ(WORD LE)=0x0005。
    const auto dto = BytesOf({0x02, 0x05, 0x00, 0xAA, 0xBB});
    const DtoEnvelope env = decoder.Decode(dto, layout);

    EXPECT_EQ(env.identity.daq_list, 0x0005U);
    EXPECT_EQ(env.identity.odt, 0x30U + 0x02U);
    ASSERT_EQ(env.payload.size(), 2U);
    EXPECT_EQ(env.payload[0], 0xAA);
    EXPECT_EQ(env.payload[1], 0xBB);
}

TEST(DtoEnvelopeDecoder, RelativeWordAlignedHasFillBeforeDaqWord) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type =
        IdentificationFieldType::RelativeWordAligned;
    layout.first_odt = 0x30;
    layout.header_bytes = 4;  // [PID(relODT)][FILL][DAQ(WORD)]

    // PID=0x02，FILL=0xAA，DAQ(WORD LE)=0x0005。
    const auto dto = BytesOf({0x02, 0xAA, 0x05, 0x00, 0x12});
    const DtoEnvelope env = decoder.Decode(dto, layout);

    EXPECT_EQ(env.identity.daq_list, 0x0005U);
    EXPECT_EQ(env.identity.odt, 0x30U + 0x02U);
    ASSERT_EQ(env.payload.size(), 1U);
    EXPECT_EQ(env.payload[0], 0x12);
}

// --------------------------------------------------------------------------
// counter / timestamp 尾段
// --------------------------------------------------------------------------

TEST(DtoEnvelopeDecoder, CounterByteParsedAfterIdField) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::Absolute;
    layout.counter_enabled = true;
        // 批次18 P1-3：首 ODT 判定只认 first_pid（与 ODT 号换算的
    // first_odt 解耦），未声明 first_pid 时 Absolute 模式按
    // 规范默认视为「非首 ODT」，CTR/TS 不出现。
    layout.first_pid = 0x00;
layout.header_bytes = 1;

    // 规范 L2496：CTR 只在首 ODT 帧出现（Absolute 下 PID==first_odt=0）。
    // [ODT=0x00][counter=0x42][payload...]
    const auto dto = BytesOf({0x00, 0x42, 0xAB});
    const DtoEnvelope env = decoder.Decode(dto, layout);

    EXPECT_EQ(env.identity.odt, 0x00U);
    ASSERT_TRUE(env.counter.has_value());
    EXPECT_EQ(*env.counter, 0x42U);
    ASSERT_EQ(env.payload.size(), 1U);
    EXPECT_EQ(env.payload[0], 0xAB);
}

TEST(DtoEnvelopeDecoder, Timestamp32ReadLe) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::Absolute;
    layout.timestamp_enabled = true;
    layout.timestamp_size_bits = 32;
        // 批次18 P1-3：首 ODT 判定只认 first_pid（与 ODT 号换算的
    // first_odt 解耦），未声明 first_pid 时 Absolute 模式按
    // 规范默认视为「非首 ODT」，CTR/TS 不出现。
    layout.first_pid = 0x00;
layout.header_bytes = 1;

    // 规范 L2534：TS 只在首 ODT 帧出现（Absolute 下 PID==first_odt=0）。
    // [ODT=0x00][ts=0x01020304 LE][payload...]
    const auto dto = BytesOf({0x00, 0x04, 0x03, 0x02, 0x01, 0xEE});
    const DtoEnvelope env = decoder.Decode(dto, layout);

    ASSERT_TRUE(env.raw_timestamp.has_value());
    EXPECT_EQ(*env.raw_timestamp, 0x01020304ULL);
    ASSERT_EQ(env.payload.size(), 1U);
    EXPECT_EQ(env.payload[0], 0xEE);
}

TEST(DtoEnvelopeDecoder, Timestamp64ReadLe) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::Absolute;
    layout.timestamp_enabled = true;
    layout.timestamp_size_bits = 64;
        // 批次18 P1-3：首 ODT 判定只认 first_pid（与 ODT 号换算的
    // first_odt 解耦），未声明 first_pid 时 Absolute 模式按
    // 规范默认视为「非首 ODT」，CTR/TS 不出现。
    layout.first_pid = 0x00;
layout.header_bytes = 1;

    // 首 ODT 帧（PID==first_odt=0）。
    // [ODT=0x00][ts=8B LE]
    const auto dto = BytesOf({0x00, 0x01, 0x02, 0x03, 0x04,
                              0x05, 0x06, 0x07, 0x08});
    const DtoEnvelope env = decoder.Decode(dto, layout);

    ASSERT_TRUE(env.raw_timestamp.has_value());
    EXPECT_EQ(*env.raw_timestamp, 0x0807060504030201ULL);
    EXPECT_TRUE(env.payload.empty());
}

TEST(DtoEnvelopeDecoder, CounterAndTimestampTogether) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::Absolute;
    layout.counter_enabled = true;
    layout.timestamp_enabled = true;
    layout.timestamp_size_bits = 16;
        // 批次18 P1-3：首 ODT 判定只认 first_pid（与 ODT 号换算的
    // first_odt 解耦），未声明 first_pid 时 Absolute 模式按
    // 规范默认视为「非首 ODT」，CTR/TS 不出现。
    layout.first_pid = 0x00;
layout.header_bytes = 1;

    // 首 ODT 帧（PID==first_odt=0）。
    // [ODT=0x00][counter=0x07][ts=0x0304 LE][payload=0x99,0x88]
    const auto dto =
        BytesOf({0x00, 0x07, 0x04, 0x03, 0x99, 0x88});
    const DtoEnvelope env = decoder.Decode(dto, layout);

    EXPECT_EQ(env.identity.odt, 0x00U);
    ASSERT_TRUE(env.counter.has_value());
    EXPECT_EQ(*env.counter, 0x07U);
    ASSERT_TRUE(env.raw_timestamp.has_value());
    EXPECT_EQ(*env.raw_timestamp, 0x0304U);
    ASSERT_EQ(env.payload.size(), 2U);
    EXPECT_EQ(env.payload[0], 0x99);
    EXPECT_EQ(env.payload[1], 0x88);
}

TEST(DtoEnvelopeDecoder, TimestampNonByteMultipleThrowsUnsupported) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::Absolute;
    layout.timestamp_enabled = true;
    layout.timestamp_size_bits = 20;  // 2.5 字节，非整字节，无法切分
    layout.header_bytes = 1;

    const auto dto = BytesOf({0x01, 0x00, 0x00, 0x00, 0x00});
    EXPECT_THROW(
        {
            try {
                (void)decoder.Decode(dto, layout);
            } catch (const XcpException& e) {
                EXPECT_EQ(e.Category(), ErrorCategory::UnsupportedFeature);
                throw;
            }
        },
        XcpException);
}

// --------------------------------------------------------------------------
// 畸形防御
// --------------------------------------------------------------------------

TEST(DtoEnvelopeDecoder, PidOffRejected) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::Absolute;
    layout.pid_off = true;  // 无识别字段，B-7 必拒
    layout.header_bytes = 0;

    const auto dto = BytesOf({0x01, 0x02});
    EXPECT_THROW(
        {
            try {
                (void)decoder.Decode(dto, layout);
            } catch (const XcpException& e) {
                EXPECT_EQ(e.Category(), ErrorCategory::MalformedPacket);
                throw;
            }
        },
        XcpException);
}

TEST(DtoEnvelopeDecoder, ShortFrameThrows) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::RelativeByte;
    layout.header_bytes = 2;

    const auto dto = BytesOf({0x02});  // 短于 2 字节识别字段
    EXPECT_THROW((void)decoder.Decode(dto, layout), XcpException);
}

TEST(DtoEnvelopeDecoder, UnknownIdentificationModeThrows) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type =
        static_cast<IdentificationFieldType>(0xFFU);
    layout.header_bytes = 4;

    const auto dto = BytesOf({0x02, 0xAA, 0x0B, 0x00});
    EXPECT_THROW(
        {
            try {
                (void)decoder.Decode(dto, layout);
            } catch (const XcpException& e) {
                EXPECT_EQ(e.Category(), ErrorCategory::MalformedPacket);
                throw;
            }
        },
        XcpException);
}

TEST(DtoEnvelopeDecoder, CounterOverflowThrows) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::Absolute;
    layout.counter_enabled = true;
        // 批次18 P1-3：首 ODT 判定只认 first_pid（与 ODT 号换算的
    // first_odt 解耦），未声明 first_pid 时 Absolute 模式按
    // 规范默认视为「非首 ODT」，CTR/TS 不出现。
    layout.first_pid = 0x00;
layout.header_bytes = 1;

    // 首 ODT 帧（PID==0）缺 counter 字节 → 越界。
    const auto dto = BytesOf({0x00});
    EXPECT_THROW(
        {
            try {
                (void)decoder.Decode(dto, layout);
            } catch (const XcpException& e) {
                EXPECT_EQ(e.Category(), ErrorCategory::MalformedPacket);
                throw;
            }
        },
        XcpException);
}

TEST(DtoEnvelopeDecoder, EmptyPayloadIsValid) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::Absolute;
    layout.header_bytes = 1;

    const auto dto = BytesOf({0x03});  // 仅识别字段，无净荷
    const DtoEnvelope env = decoder.Decode(dto, layout);

    EXPECT_EQ(env.identity.odt, 0x03U);
    EXPECT_TRUE(env.payload.empty());
}

// --------------------------------------------------------------------------
// F-06：CTR 取代 FILL 字节（原始 PDF 第 97-98 页 Figure 56）
// --------------------------------------------------------------------------

TEST(DtoEnvelopeDecoder, AlignedCounterReplacesFillByte) {
    // (WORD, aligned) 下 CTR 占用识别字段内的 FILL 槽位（偏移 1），
    // 不额外增加帧长——这正是该模式存在的目的（保持对齐且不引入额外填充）。
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type =
        IdentificationFieldType::RelativeWordAligned;
    layout.first_odt = 0x00;
    layout.counter_enabled = true;
    layout.header_bytes = 4;

    // [PID=0x00][CTR=0x42][DAQ WORD LE=0x0007][payload]
    const auto dto = BytesOf({0x00, 0x42, 0x07, 0x00, 0x99});
    const DtoEnvelope env = decoder.Decode(dto, layout);

    ASSERT_TRUE(env.counter.has_value());
    EXPECT_EQ(*env.counter, 0x42U);       // CTR 来自 FILL 槽位
    EXPECT_EQ(env.identity.daq_list, 0x0007U);
    ASSERT_EQ(env.payload.size(), 1U);    // 净荷仍自 byte4，未因 CTR 后移
    EXPECT_EQ(env.payload[0], 0x99);
}

TEST(DtoEnvelopeDecoder, NonAlignedCounterSitsAfterIdentificationField) {
    // 其余模式下 CTR 位于识别字段**之后**，额外占 1 字节。
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::RelativeByte;
    layout.counter_enabled = true;
    layout.header_bytes = 2;

    const auto dto = BytesOf({0x00, 0x07, 0x42, 0x99});
    const DtoEnvelope env = decoder.Decode(dto, layout);

    ASSERT_TRUE(env.counter.has_value());
    EXPECT_EQ(*env.counter, 0x42U);
    EXPECT_EQ(env.identity.daq_list, 0x0007U);
    ASSERT_EQ(env.payload.size(), 1U);
    EXPECT_EQ(env.payload[0], 0x99);
}

// --------------------------------------------------------------------------
// F-07：会话字节序影响 DAQ 字段与时间戳（不再固定小端）
// --------------------------------------------------------------------------

TEST(DtoEnvelopeDecoder, MotorolaByteOrderDecodesDaqWordBigEndian) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Motorola);
    DtoFrameLayout layout;
    layout.identification_field_type =
        IdentificationFieldType::RelativeWordAligned;
    layout.header_bytes = 4;

    // DAQ WORD 大端：0x0102 → 字节序 0x01 0x02。
    const auto dto = BytesOf({0x00, 0xAA, 0x01, 0x02, 0x77});
    const DtoEnvelope env = decoder.Decode(dto, layout);

    EXPECT_EQ(env.identity.daq_list, 0x0102U);
    ASSERT_EQ(env.payload.size(), 1U);
    EXPECT_EQ(env.payload[0], 0x77);
}

TEST(DtoEnvelopeDecoder, MotorolaByteOrderDecodesTimestampBigEndian) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Motorola);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::Absolute;
        // 批次18 P1-3：首 ODT 判定只认 first_pid（与 ODT 号换算的
    // first_odt 解耦），未声明 first_pid 时 Absolute 模式按
    // 规范默认视为「非首 ODT」，CTR/TS 不出现。
    layout.first_pid = 0x00;
layout.header_bytes = 1;
    layout.timestamp_enabled = true;
    layout.timestamp_size_bits = 32;

    // 大端时间戳 0x01020304。
    const auto dto = BytesOf({0x00, 0x01, 0x02, 0x03, 0x04});
    const DtoEnvelope env = decoder.Decode(dto, layout);

    ASSERT_TRUE(env.raw_timestamp.has_value());
    EXPECT_EQ(*env.raw_timestamp, 0x01020304ULL);
}

TEST(DtoEnvelopeDecoder, IntelByteOrderDecodesTimestampLittleEndian) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::Absolute;
        // 批次18 P1-3：首 ODT 判定只认 first_pid（与 ODT 号换算的
    // first_odt 解耦），未声明 first_pid 时 Absolute 模式按
    // 规范默认视为「非首 ODT」，CTR/TS 不出现。
    layout.first_pid = 0x00;
layout.header_bytes = 1;
    layout.timestamp_enabled = true;
    layout.timestamp_size_bits = 32;

    const auto dto = BytesOf({0x00, 0x04, 0x03, 0x02, 0x01});
    const DtoEnvelope env = decoder.Decode(dto, layout);

    ASSERT_TRUE(env.raw_timestamp.has_value());
    EXPECT_EQ(*env.raw_timestamp, 0x01020304ULL);
}

// --------------------------------------------------------------------------
// F-08：DAQ_KEY_BYTE → 识别字段模式映射（规范 Table 143 / Figure 51-53）
// --------------------------------------------------------------------------

TEST(DtoEnvelopeDecoder, KeyByteMapsToSpecIdentificationFieldType) {
    EXPECT_EQ(IdentificationFieldTypeFromKeyByte(0U),
              IdentificationFieldType::Absolute);
    EXPECT_EQ(IdentificationFieldTypeFromKeyByte(1U),
              IdentificationFieldType::RelativeByte);
    EXPECT_EQ(IdentificationFieldTypeFromKeyByte(2U),
              IdentificationFieldType::RelativeWord);
    // wire code 3（XCPlite 申报的 DAQ_HDR_ODT_FIL_DAQW）是标准 (WORD, aligned)。
    EXPECT_EQ(IdentificationFieldTypeFromKeyByte(3U),
              IdentificationFieldType::RelativeWordAligned);
    // 4..255 非法。
    EXPECT_FALSE(IdentificationFieldTypeFromKeyByte(4U).has_value());
    EXPECT_FALSE(IdentificationFieldTypeFromKeyByte(0xFFU).has_value());
}

TEST(DtoEnvelopeDecoder, MinimumBytesMatchSpecFigures) {
    EXPECT_EQ(IdentificationFieldMinimumBytes(
                  IdentificationFieldType::Absolute),
              1U);
    EXPECT_EQ(IdentificationFieldMinimumBytes(
                  IdentificationFieldType::RelativeByte),
              2U);
    EXPECT_EQ(IdentificationFieldMinimumBytes(
                  IdentificationFieldType::RelativeWord),
              3U);
    EXPECT_EQ(IdentificationFieldMinimumBytes(
                  IdentificationFieldType::RelativeWordAligned),
              4U);
}

TEST(DtoEnvelopeDecoder, OnlyAlignedModeMergesCounterIntoIdentification) {
    EXPECT_TRUE(IdentificationFieldMergesCounter(
        IdentificationFieldType::RelativeWordAligned));
    EXPECT_FALSE(IdentificationFieldMergesCounter(
        IdentificationFieldType::Absolute));
    EXPECT_FALSE(IdentificationFieldMergesCounter(
        IdentificationFieldType::RelativeByte));
    EXPECT_FALSE(IdentificationFieldMergesCounter(
        IdentificationFieldType::RelativeWord));
}



// --------------------------------------------------------------------------
// F1：CTR / TS 只随每采样周期首 ODT 帧（规范 L2496/L2510/L2534）
// 默认 counter_first_odt_only / timestamp_first_odt_only 均为 true。
//
// 注意：DtoEnvelope::payload 是指向入参帧缓冲的 span，**不得**直接用
// Decode(BytesOf({...}), layout) —— 临时帧在完整表达式结束即析构，读到的
// 是悬空内容。本组用例一律先把帧绑定到具名局部变量。
// --------------------------------------------------------------------------

TEST(DtoEnvelopeDecoder, CounterOnlyOnFirstOdtRelativeByte) {
    // M1 最小判别例（评估报告 §3）：RelativeByte、无 TS、每 ODT 2B 净荷。
    // 首帧 00 01 07 11 22（PID=0, DAQ=1, CTR=0x07, payload=11 22）；
    // 次帧 01 01 33 44（PID=1, DAQ=1, 无 CTR，payload=33 44）。
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::RelativeByte;
    layout.first_odt = 0x10;  // 列表首个 ODT 绝对号：identity.odt = 0x10 + PID
    layout.counter_enabled = true;
    layout.header_bytes = 2;
    ASSERT_TRUE(layout.counter_first_odt_only);

    const auto first_frame = BytesOf({0x00, 0x01, 0x07, 0x11, 0x22});
    const DtoEnvelope first = decoder.Decode(first_frame, layout);
    ASSERT_TRUE(first.counter.has_value());
    EXPECT_EQ(*first.counter, 0x07U);
    EXPECT_EQ(first.identity.odt, 0x10U);
    ASSERT_EQ(first.payload.size(), 2U);
    EXPECT_EQ(first.payload[0], 0x11);
    EXPECT_EQ(first.payload[1], 0x22);

    const auto second_frame = BytesOf({0x01, 0x01, 0x33, 0x44});
    const DtoEnvelope second = decoder.Decode(second_frame, layout);
    EXPECT_FALSE(second.counter.has_value());  // 非首 ODT 不消费计数器字节
    EXPECT_EQ(second.identity.odt, 0x11U);
    ASSERT_EQ(second.payload.size(), 2U);  // 净荷逐字节一致，未被错切
    EXPECT_EQ(second.payload[0], 0x33);
    EXPECT_EQ(second.payload[1], 0x44);
}

TEST(DtoEnvelopeDecoder, CounterFirstOdtEscapeHatchKeepsLegacyPerFrame) {
    // counter_first_odt_only=false：逐帧旧口径逃生门（非规范 Slave），
    // 次帧仍消费 1 字节计数器。
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::RelativeByte;
    layout.first_odt = 0x10;
    layout.counter_enabled = true;
    layout.counter_first_odt_only = false;
    layout.header_bytes = 2;

    const auto frame = BytesOf({0x01, 0x01, 0x33, 0x44});
    const DtoEnvelope second = decoder.Decode(frame, layout);
    ASSERT_TRUE(second.counter.has_value());
    EXPECT_EQ(*second.counter, 0x33U);
    ASSERT_EQ(second.payload.size(), 1U);
    EXPECT_EQ(second.payload[0], 0x44);
}

TEST(DtoEnvelopeDecoder, TimestampOnlyOnFirstOdtRelativeWord) {
    // RelativeWord：首帧带 TS，次帧（PID=1）整段跳过，净荷不前移。
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::RelativeWord;
    layout.first_odt = 0x10;
    layout.timestamp_enabled = true;
    layout.timestamp_size_bits = 16;
    layout.header_bytes = 3;
    ASSERT_TRUE(layout.timestamp_first_odt_only);

    // [PID=0][DAQ=0x0001 LE][ts=0x0203 LE][payload=0x77]
    const auto first_frame = BytesOf({0x00, 0x01, 0x00, 0x03, 0x02, 0x77});
    const DtoEnvelope first = decoder.Decode(first_frame, layout);
    ASSERT_TRUE(first.raw_timestamp.has_value());
    EXPECT_EQ(*first.raw_timestamp, 0x0203U);
    ASSERT_EQ(first.payload.size(), 1U);
    EXPECT_EQ(first.payload[0], 0x77);

    // [PID=1][DAQ=0x0001 LE][payload=0x88 0x99] —— 次帧无 TS 段
    const auto second_frame = BytesOf({0x01, 0x01, 0x00, 0x88, 0x99});
    const DtoEnvelope second = decoder.Decode(second_frame, layout);
    EXPECT_FALSE(second.raw_timestamp.has_value());
    ASSERT_EQ(second.payload.size(), 2U);
    EXPECT_EQ(second.payload[0], 0x88);
    EXPECT_EQ(second.payload[1], 0x99);
}

TEST(DtoEnvelopeDecoder, TimestampFirstOdtAppliesToAbsoluteMode) {
    // D2b：规范 L2534 无 Absolute 例外——首 ODT 门控同样适用于 Absolute。
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::Absolute;
    layout.first_odt = 0x20;
    layout.first_pid = 0x20;  // 批次18 P1-3：首 ODT 判定依据
    layout.timestamp_enabled = true;
    layout.timestamp_size_bits = 16;
    layout.header_bytes = 1;

    // 首 ODT 帧（PID==0x20）：[PID][ts][payload]
    const auto first_frame = BytesOf({0x20, 0x03, 0x02, 0x77});
    const DtoEnvelope first = decoder.Decode(first_frame, layout);
    ASSERT_TRUE(first.raw_timestamp.has_value());
    EXPECT_EQ(*first.raw_timestamp, 0x0203U);
    ASSERT_EQ(first.payload.size(), 1U);
    EXPECT_EQ(first.payload[0], 0x77);

    // 非首 ODT 帧（PID==0x21）：无 TS 段，净荷 = 全部尾随字节
    const auto second_frame = BytesOf({0x21, 0x88, 0x99});
    const DtoEnvelope second = decoder.Decode(second_frame, layout);
    EXPECT_FALSE(second.raw_timestamp.has_value());
    EXPECT_EQ(second.identity.odt, 1U);
    ASSERT_EQ(second.payload.size(), 2U);
    EXPECT_EQ(second.payload[0], 0x88);
    EXPECT_EQ(second.payload[1], 0x99);
}

TEST(DtoEnvelopeDecoder, AlignedFillOnNonFirstOdtIsNotCounter) {
    // WORD aligned：非首 ODT 的 FILL 不得读作 CTR（否则会把 FILL 计入缺口）。
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type =
        IdentificationFieldType::RelativeWordAligned;
    layout.first_odt = 0x10;
    layout.counter_enabled = true;
    layout.header_bytes = 4;

    // 首 ODT：[PID=0][CTR=0x42][DAQ=0x0007]
    const auto first_frame = BytesOf({0x00, 0x42, 0x07, 0x00});
    const DtoEnvelope first = decoder.Decode(first_frame, layout);
    ASSERT_TRUE(first.counter.has_value());
    EXPECT_EQ(*first.counter, 0x42U);

    // 非首 ODT：[PID=1][FILL=0xAA][DAQ=0x0007][payload]
    const auto second_frame = BytesOf({0x01, 0xAA, 0x07, 0x00, 0x55});
    const DtoEnvelope second = decoder.Decode(second_frame, layout);
    EXPECT_FALSE(second.counter.has_value());  // FILL 不是计数器
    ASSERT_EQ(second.payload.size(), 1U);
    EXPECT_EQ(second.payload[0], 0x55);
}

TEST(DtoEnvelopeDecoder, CounterAndTimestampBothOnlyOnFirstOdt) {
    // RelativeByte + CTR + TS 同时开启：仅首帧两段都在，次帧都无。
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::RelativeByte;
    layout.first_odt = 0x10;
    layout.counter_enabled = true;
    layout.timestamp_enabled = true;
    layout.timestamp_size_bits = 16;
    layout.header_bytes = 2;

    // 首帧：[PID=0][DAQ=1][CTR=0x05][ts=0x0102 LE][payload=0xAA]
    const auto first_frame = BytesOf({0x00, 0x01, 0x05, 0x02, 0x01, 0xAA});
    const DtoEnvelope first = decoder.Decode(first_frame, layout);
    ASSERT_TRUE(first.counter.has_value());
    EXPECT_EQ(*first.counter, 0x05U);
    ASSERT_TRUE(first.raw_timestamp.has_value());
    EXPECT_EQ(*first.raw_timestamp, 0x0102U);
    ASSERT_EQ(first.payload.size(), 1U);
    EXPECT_EQ(first.payload[0], 0xAA);

    // 次帧：[PID=1][DAQ=1][payload=0xBB 0xCC] —— 无 CTR、无 TS
    const auto second_frame = BytesOf({0x01, 0x01, 0xBB, 0xCC});
    const DtoEnvelope second = decoder.Decode(second_frame, layout);
    EXPECT_FALSE(second.counter.has_value());
    EXPECT_FALSE(second.raw_timestamp.has_value());
    ASSERT_EQ(second.payload.size(), 2U);
    EXPECT_EQ(second.payload[0], 0xBB);
    EXPECT_EQ(second.payload[1], 0xCC);
}

TEST(DtoEnvelopeDecoder, LegacyPerFrameTimestampAndCounterEscapeHatch) {
    // 两旗标均置 false：逐帧旧口径逐字节回归。
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::RelativeByte;
    layout.first_odt = 0x10;
    layout.counter_enabled = true;
    layout.counter_first_odt_only = false;
    layout.timestamp_enabled = true;
    layout.timestamp_first_odt_only = false;
    layout.timestamp_size_bits = 8;
    layout.header_bytes = 2;

    // 次帧仍按旧口径：[PID=1][DAQ=1][CTR=0x09][ts=0x0A][payload=0xBB]
    const auto frame = BytesOf({0x01, 0x01, 0x09, 0x0A, 0xBB});
    const DtoEnvelope second = decoder.Decode(frame, layout);
    ASSERT_TRUE(second.counter.has_value());
    EXPECT_EQ(*second.counter, 0x09U);
    ASSERT_TRUE(second.raw_timestamp.has_value());
    EXPECT_EQ(*second.raw_timestamp, 0x0AU);
    ASSERT_EQ(second.payload.size(), 1U);
    EXPECT_EQ(second.payload[0], 0xBB);
}

TEST(DtoEnvelopeDecoder, NonByteTimestampRejectedEvenOnNonFirstOdt) {
    // 非整字节时间戳是**布局**错误，非首 ODT 帧同样必须拒绝（不静默降级）。
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::Absolute;
    layout.first_odt = 0x20;
    layout.timestamp_enabled = true;
    layout.timestamp_size_bits = 20;
    layout.header_bytes = 1;

    const auto frame = BytesOf({0x21, 0xAA, 0xBB});  // 非首 ODT 帧
    EXPECT_THROW((void)decoder.Decode(frame, layout), XcpException);
}

// --------------------------------------------------------------------------
// 批次18 P1-3：first_pid 与 first_odt 职责解耦
// --------------------------------------------------------------------------

TEST(DtoEnvelopeDecoder, FirstOdtJudgedByFirstPidNotByFirstOdt) {
    // 回归：拆分前用 first_odt 判首 ODT，导致「只设换算基准、不设 FIRST_PID」
    // 的调用方把任意帧都判成首 ODT。拆分后 first_odt 只做号换算，判定看
    // first_pid：二者不同值时，首 ODT 只能是 PID == first_pid 的帧。
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::Absolute;
    layout.first_odt = 0x10;   // 换算基准：identity.odt = PID - 0x10
    layout.first_pid = 0x20;   // 真正的首 ODT 是 PID 0x20
    layout.counter_enabled = true;
    layout.header_bytes = 1;

    // 注意：DtoEnvelope::payload 是 std::span，指向传入的 dto 缓冲区；
    // 必须用具名变量持有 dto，否则临时对象析构后 payload 悬垂。
    // PID 0x10：换算上是 ODT 0，但**不是** FIRST_PID → 按规范无 CTR。
    const auto not_first_dto = BytesOf({0x10, 0xAA, 0xBB});
    const DtoEnvelope not_first = decoder.Decode(not_first_dto, layout);
    EXPECT_EQ(not_first.identity.odt, 0x00U);
    EXPECT_FALSE(not_first.counter.has_value())
        << "首 ODT 判定误用了 first_odt（换算基准），应为 first_pid";
    ASSERT_EQ(not_first.payload.size(), 2U);
    EXPECT_EQ(not_first.payload[0], 0xAA);

    // PID 0x20：FIRST_PID → 首 ODT 帧，带 CTR。
    const auto first_dto = BytesOf({0x20, 0x42, 0xCC});
    const DtoEnvelope first = decoder.Decode(first_dto, layout);
    EXPECT_EQ(first.identity.odt, 0x10U);
    ASSERT_TRUE(first.counter.has_value());
    EXPECT_EQ(*first.counter, 0x42U);
    ASSERT_EQ(first.payload.size(), 1U);
    EXPECT_EQ(first.payload[0], 0xCC);
}

TEST(DtoEnvelopeDecoder, AbsoluteWithoutFirstPidFollowsSpecDefaultNotPerFrame) {
    // first_pid 未取证时**不得静默放宽**成逐帧口径：Absolute 模式按规范默认
    // 视为非首 ODT，CTR/TS 两级门控都不放行，全部尾随字节归入净荷。
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    DtoFrameLayout layout;
    layout.identification_field_type = IdentificationFieldType::Absolute;
    layout.counter_enabled = true;
    layout.timestamp_enabled = true;
    layout.timestamp_size_bits = 8;
    layout.header_bytes = 1;
    ASSERT_FALSE(layout.first_pid.has_value());

    const auto dto = BytesOf({0x00, 0x42, 0x0A, 0xBB});
    const DtoEnvelope env = decoder.Decode(dto, layout);
    EXPECT_FALSE(env.counter.has_value());
    EXPECT_FALSE(env.raw_timestamp.has_value());
    ASSERT_EQ(env.payload.size(), 3U);
    EXPECT_EQ(env.payload[0], 0x42);
    EXPECT_EQ(env.payload[1], 0x0A);
    EXPECT_EQ(env.payload[2], 0xBB);
}
// --------------------------------------------------------------------------
// 补测（方案 §3.5-1）：4 种识别模式 × 3 种信封段组合（仅 CTR / 仅时间戳 /
// 两者）× {首 ODT, 非首 ODT} 的全矩阵，共 24 格。
// 每格断言：CTR 与 raw_timestamp 只在首 ODT 帧出现；identity 的 ODT/DAQ
// 号与净荷逐字节一致（非首 ODT 帧既不消费 CTR/TS 字节，也不截断净荷）。
// --------------------------------------------------------------------------
TEST(DtoEnvelopeDecoder, FirstOdtGatingMatrixCoversEveryModeAndEnvelope) {
    const DtoEnvelopeDecoder decoder(ByteOrder::Intel);
    const IdentificationFieldType modes[] = {
        IdentificationFieldType::Absolute,
        IdentificationFieldType::RelativeByte,
        IdentificationFieldType::RelativeWord,
        IdentificationFieldType::RelativeWordAligned,
    };
    for (int envelope_mode = 0; envelope_mode < 3; ++envelope_mode) {
        const bool counter_enabled = envelope_mode != 1;    // 1 = 仅时间戳
        const bool timestamp_enabled = envelope_mode != 0;  // 0 = 仅 CTR
        for (const IdentificationFieldType mode : modes) {
            for (const bool first_odt : {true, false}) {
                SCOPED_TRACE(::testing::Message()
                             << "mode=" << static_cast<int>(mode)
                             << " envelope=" << envelope_mode
                             << " first_odt=" << first_odt);
                DtoFrameLayout layout;
                layout.identification_field_type = mode;
                layout.counter_enabled = counter_enabled;
                layout.timestamp_enabled = timestamp_enabled;
                layout.timestamp_size_bits = 16;
                constexpr std::uint8_t kCounter = 0x5AU;
                constexpr std::uint16_t kTimestamp = 0x0102U;
                const Bytes payload{0x11U, 0x22U, 0x33U};

                Bytes frame;
                std::uint8_t expected_odt = 0;
                std::uint16_t expected_daq = 0;
                switch (mode) {
                    case IdentificationFieldType::Absolute:
                        layout.first_odt = 0x20;
                        layout.first_pid = 0x20;
                        layout.header_bytes = 1;
                        frame.push_back(first_odt ? 0x20U : 0x21U);
                        expected_odt = first_odt ? 0U : 1U;
                        break;
                    case IdentificationFieldType::RelativeByte:
                        layout.first_odt = 0x10;
                        layout.header_bytes = 2;
                        frame.push_back(first_odt ? 0x00U : 0x01U);
                        frame.push_back(0x07U);
                        expected_odt = first_odt ? 0x10U : 0x11U;
                        expected_daq = 0x07U;
                        break;
                    case IdentificationFieldType::RelativeWord:
                        layout.first_odt = 0x10;
                        layout.header_bytes = 3;
                        frame.push_back(first_odt ? 0x00U : 0x01U);
                        frame.push_back(0x07U);
                        frame.push_back(0x00U);
                        expected_odt = first_odt ? 0x10U : 0x11U;
                        expected_daq = 0x0007U;
                        break;
                    case IdentificationFieldType::RelativeWordAligned:
                        layout.first_odt = 0x10;
                        layout.header_bytes = 4;
                        frame.push_back(first_odt ? 0x00U : 0x01U);
                        // FILL 槽位：首帧且启用计数器时由 CTR 取代（不额外占长）；
                        // 非首帧或未启用时写自由填充值 0xAA。
                        frame.push_back(counter_enabled && first_odt
                                            ? kCounter
                                            : 0xAAU);
                        frame.push_back(0x07U);
                        frame.push_back(0x00U);
                        expected_odt = first_odt ? 0x10U : 0x11U;
                        expected_daq = 0x0007U;
                        break;
                }
                if (counter_enabled && first_odt &&
                    mode != IdentificationFieldType::RelativeWordAligned) {
                    frame.push_back(kCounter);
                }
                if (timestamp_enabled && first_odt) {
                    frame.push_back(
                        static_cast<std::uint8_t>(kTimestamp & 0xFFU));
                    frame.push_back(
                        static_cast<std::uint8_t>(kTimestamp >> 8U));
                }
                frame.insert(frame.end(), payload.begin(), payload.end());

                const DtoEnvelope env = decoder.Decode(frame, layout);
                EXPECT_EQ(env.identity.odt, expected_odt);
                EXPECT_EQ(env.identity.daq_list, expected_daq);
                if (counter_enabled && first_odt) {
                    ASSERT_TRUE(env.counter.has_value());
                    EXPECT_EQ(*env.counter, kCounter);
                } else {
                    EXPECT_FALSE(env.counter.has_value());
                }
                if (timestamp_enabled && first_odt) {
                    ASSERT_TRUE(env.raw_timestamp.has_value());
                    EXPECT_EQ(*env.raw_timestamp, kTimestamp);
                } else {
                    EXPECT_FALSE(env.raw_timestamp.has_value());
                }
                ASSERT_EQ(env.payload.size(), payload.size());
                for (std::size_t i = 0; i < payload.size(); ++i) {
                    EXPECT_EQ(env.payload[i], payload[i])
                        << "payload byte " << i;
                }
            }
        }
    }
}

}  // namespace
}  // namespace calmcar::xcp
