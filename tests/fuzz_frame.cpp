// ============================================================================
//  帧解析模糊测试（确定性随机，不依赖 libFuzzer）
//  ---------------------------------------------------------------------------
//  目的：证明「喂任意垃圾字节」时解析器不会崩溃、不会死循环、缓冲区不会无界增长。
//  规则：
//    * 每次 takeMbtcpFrame 返回 false 时，要么在等更多字节（长度合法且未收齐），
//      要么已经消费了 1 个字节（非法长度重对齐）——不允许「原地不动」。
//    * 缓冲区超过上限就重置，模拟上层丢弃脏数据。
//
//  用法：mb_fuzz [iterations]（默认 300000）；CI 里用 ASan 版本跑。
// ============================================================================
#include <QByteArray>

#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "../src/common/Crc16.h"
#include "../src/protocol/ModbusFrame.h"

using namespace mb;

namespace {

std::uint32_t g_state = 0x12345678u;

std::uint32_t nextRandom()
{
    g_state = g_state * 1664525u + 1013904223u;
    return g_state;
}

}  // namespace

int main(int argc, char** argv)
{
    const long iterations = argc > 1 ? std::atol(argv[1]) : 300000;
    if (iterations <= 0) {
        std::fprintf(stderr, "iterations must be positive\n");
        return 2;
    }

    QByteArray rx;
    QByteArray frameBytes;
    long frames = 0;
    long rejected = 0;
    long resets = 0;

    for (long step = 0; step < iterations; ++step) {
        // 大部分时候喂随机字节；偶尔混入一帧结构合法的请求，
        // 让解析器既有垃圾也有真帧可解析（否则 PDU 解析分支几乎跑不到）。
        if ((step % 5) == 0) {
            const quint16 tid = static_cast<quint16>(nextRandom() & 0xFFFF);
            const quint16 addr = static_cast<quint16>(nextRandom() & 0x00FF);
            const quint16 count = static_cast<quint16>(1 + nextRandom() % 8);
            rx.append(frame::wrapMbtcp(tid, 1, frame::buildReadPdu(Func::ReadHoldingRegs, addr, count)));
        } else {
            const int chunk = 1 + static_cast<int>(nextRandom() % 8);
            for (int i = 0; i < chunk; ++i) {
                rx.append(static_cast<char>(nextRandom() & 0xFF));
            }
        }
        if (rx.size() > 4096) {           // 上层丢弃脏数据，避免无界增长
            rx.clear();
            ++resets;
        }

        // 反复切帧，直到切不出来
        int guard = 0;
        while (true) {
            const int before = rx.size();
            const bool got = frame::takeMbtcpFrame(rx, frameBytes);

            if (got) {
                ++frames;
                QVector<quint16> regs;
                QString error;
                // 解析失败是正常结果，只要不崩
                if (!frame::parseReadPdu(frameBytes.mid(7), Func::ReadHoldingRegs, regs, &error)) {
                    ++rejected;
                }
                continue;
            }

            // 没切出帧：必须「在等更多字节」或「已经消费了字节」
            if (rx.size() == before) {
                // 不足 6 字节时读取不了长度字段，等更多数据是合法行为
                bool waiting = rx.size() < 6;
                if (!waiting) {
                    const quint16 length = static_cast<quint16>(
                        (static_cast<quint8>(rx.at(4)) << 8) | static_cast<quint8>(rx.at(5)));
                    const int total = 6 + length;
                    waiting = (length >= 2 && length <= 260 && total > rx.size());
                }
                if (!waiting) {
                    std::fprintf(stderr,
                                 "parser made no progress at step %ld (buffer=%d, before=%d)\n",
                                 step, static_cast<int>(rx.size()), before);
                    return 1;
                }
            }
            break;
        }

        if (++guard > 100000) {
            std::fprintf(stderr, "inner loop guard tripped\n");
            return 1;
        }

        // 顺带对 CRC 做随机长度调用，确保不越界（ASan 下最有价值）
        if ((step % 97) == 0 && !rx.isEmpty()) {
            const int len = static_cast<int>(nextRandom() % static_cast<std::uint32_t>(rx.size() + 1));
            (void)crc16(reinterpret_cast<const quint8*>(rx.constData()), len);
        }
    }

    std::printf("fuzz done: iterations=%ld, frames=%ld, rejected=%ld, buffer resets=%ld\n",
                iterations, frames, rejected, resets);
    return 0;
}
