// ============================================================================
//  边界与故障注入测试
//  ---------------------------------------------------------------------------
//  为什么单独一个 target：冒烟测试证明「正常路径能跑」，这个文件证明
//  「异常路径不会崩、不会错、不会死循环」——也就是别人说「玩具项目」时，
//  最容易被质疑的那部分：边界、负向用例、并发容器的语义。
//
//  覆盖：
//    * RTU 分片到达（1 字节一喂）、两帧粘连、垃圾前缀、非法长度重对齐、260 边界
//    * CRC 已知向量 + 篡改拒绝、异常 PDU、功能码不匹配、字节数为奇数、数据不足
//    * BoundedQueue：满则拒绝、popBatch 上限、close 语义
//    * RingBuffer：覆盖最旧、快照顺序
// ============================================================================
#include <QByteArray>
#include <QVector>

#include <cstdio>
#include <cstring>
#include <vector>

#include "../src/common/Containers.h"
#include "../src/common/Crc16.h"
#include "../src/protocol/ModbusFrame.h"

using namespace mb;

namespace {

int g_failed = 0;
int g_checked = 0;

void check(bool ok, const char* what)
{
    ++g_checked;
    if (ok) {
        std::printf("  [ ok ] %s\n", what);
    } else {
        ++g_failed;
        std::printf("  [FAIL] %s\n", what);
    }
}

QByteArray makeFrame(quint16 tid, quint8 unit, quint8 func, quint16 addr, quint16 count)
{
    return frame::wrapMbtcp(tid, unit, frame::buildReadPdu(static_cast<Func>(func), addr, count));
}

// ------------------------------------------------------------------ TCP 切帧
void testSplitDelivery()
{
    std::printf("[1] TCP 分片到达：一次只喂 1 字节\n");
    const QByteArray frameBytes = makeFrame(0x1234, 1, 0x03, 0x0000, 0x0001);
    QByteArray rx;
    QByteArray out;
    int extractedBeforeComplete = 0;
    for (int i = 0; i < frameBytes.size(); ++i) {
        rx.append(frameBytes.at(i));
        if (i + 1 < frameBytes.size()) {
            if (frame::takeMbtcpFrame(rx, out)) ++extractedBeforeComplete;
        }
    }
    check(extractedBeforeComplete == 0, "帧没到齐之前不切帧");
    check(frame::takeMbtcpFrame(rx, out), "收齐后切出一帧");
    check(out == frameBytes, "切出的字节与原始帧一致");
    check(rx.isEmpty(), "缓冲区已清空");
}

void testMergedFrames()
{
    std::printf("[2] 两帧粘在一起\n");
    const QByteArray a = makeFrame(1, 1, 0x03, 0x0000, 0x0002);
    const QByteArray b = makeFrame(2, 1, 0x03, 0x000A, 0x0001);
    QByteArray rx = a + b;
    QByteArray out1;
    QByteArray out2;
    check(frame::takeMbtcpFrame(rx, out1) && out1 == a, "第一次切出第一帧");
    check(frame::takeMbtcpFrame(rx, out2) && out2 == b, "第二次切出第二帧");
    check(rx.isEmpty(), "两帧都消费完");
}

void testGarbagePrefix()
{
    std::printf("[3] 垃圾前缀：逐字节滑动重同步\n");
    const QByteArray good = makeFrame(0x0102, 1, 0x03, 0x0000, 0x0001);
    QByteArray rx;
    rx.append('\xDE');
    rx.append('\xAD');
    rx.append(good);
    QByteArray out;
    int attempts = 0;
    while (!frame::takeMbtcpFrame(rx, out) && attempts < 8) ++attempts;
    check(out == good, "跳过垃圾后仍能切出正确帧");
    check(attempts > 0, "确实经历了重对齐（而不是一次就成功）");
}

void testInvalidLength()
{
    std::printf("[4] 非法长度：0 / 0xFFFF / 261\n");
    for (quint16 badLength : {quint16(0), quint16(0xFFFF), quint16(261)}) {
        QByteArray rx;
        rx.append('\x00');                 // tid hi
        rx.append('\x01');                 // tid lo
        rx.append('\x00');                 // proto hi
        rx.append('\x00');                 // proto lo
        rx.append(static_cast<char>((badLength >> 8) & 0xFF));
        rx.append(static_cast<char>(badLength & 0xFF));
        rx.append('\x01');                 // unit
        rx.append(QByteArray(16, '\x00')); // 一些数据
        QByteArray out;
        const int before = rx.size();
        const bool got = frame::takeMbtcpFrame(rx, out);
        check(!got, "非法长度不产出帧");
        check(rx.size() == before - 1, "只丢 1 字节（可恢复，不清空整个缓冲）");
    }
}

void testMaxAdmissibleLength()
{
    std::printf("[5] 260 字节上限的合法帧\n");
    // MBAP 长度字段 = unit(1) + PDU；总长 = 6 + length。取 260 总长 → length = 254
    const int pduSize = 253;
    QByteArray pdu(pduSize, '\x00');
    pdu[0] = static_cast<char>(0x03);
    pdu[1] = static_cast<char>(pduSize - 2);
    const QByteArray frameBytes = frame::wrapMbtcp(0x2222, 1, pdu);
    check(frameBytes.size() == 260, "构造出 260 字节的合法帧");

    QByteArray rx = frameBytes;
    QByteArray out;
    check(frame::takeMbtcpFrame(rx, out) && out.size() == 260, "260 字节帧可以切出");
}

// ------------------------------------------------------------------ CRC / PDU
void testCrcVectors()
{
    std::printf("[6] CRC 已知向量与篡改拒绝\n");
    QByteArray body;
    body.append('\x01');
    body.append('\x03');
    body.append('\x00');
    body.append('\x00');
    body.append('\x00');
    body.append('\x01');
    const QByteArray withCrc = mb::rtuAppendCrc(body);
    check(withCrc.toHex() == "010300000001840a", "CRC = 0x0A84，低字节在前 (84 0A)");
    check(mb::rtuCheckCrc(withCrc), "校验通过");

    QByteArray tampered = withCrc;
    tampered[3] = static_cast<char>(tampered.at(3) ^ 0x01);
    check(!mb::rtuCheckCrc(tampered), "篡改 1 bit 后校验失败");
}

void testExceptionPdu()
{
    std::printf("[7] 异常 PDU / 功能码不匹配 / 长度异常\n");
    QVector<quint16> regs;
    QString error;

    QByteArray exceptionPdu;
    exceptionPdu.append(static_cast<char>(0x83));   // 0x03 | 0x80
    exceptionPdu.append(static_cast<char>(0x02));   // 非法数据地址
    check(!frame::parseReadPdu(exceptionPdu, Func::ReadHoldingRegs, regs, &error),
          "异常 PDU 被识别为失败");
    check(error.contains(QStringLiteral("非法数据地址")), "异常码翻译正确");

    QByteArray wrongFunc;
    wrongFunc.append(static_cast<char>(0x04));
    wrongFunc.append(static_cast<char>(0x02));
    wrongFunc.append('\x00');
    wrongFunc.append('\x01');
    error.clear();
    check(!frame::parseReadPdu(wrongFunc, Func::ReadHoldingRegs, regs, &error),
          "功能码不匹配被拒绝");

    QByteArray oddBytes;
    oddBytes.append(static_cast<char>(0x03));
    oddBytes.append(static_cast<char>(0x03));   // 3 字节，非偶数
    oddBytes.append("\x00\x01\x02", 3);
    error.clear();
    check(!frame::parseReadPdu(oddBytes, Func::ReadHoldingRegs, regs, &error),
          "字节数为奇数被拒绝");

    QByteArray shortData;
    shortData.append(static_cast<char>(0x03));
    shortData.append(static_cast<char>(0x04));  // 声称 4 字节
    shortData.append("\x00\x01", 2);            // 实际只有 2 字节
    error.clear();
    check(!frame::parseReadPdu(shortData, Func::ReadHoldingRegs, regs, &error),
          "数据不足被拒绝");
}

// ------------------------------------------------------------------ 容器
void testBoundedQueue()
{
    std::printf("[8] BoundedQueue：满则拒绝 / 批量上限 / close\n");
    mb::BoundedQueue<int> queue(2);
    check(queue.tryPush(1), "第 1 条入队");
    check(queue.tryPush(2), "第 2 条入队");
    check(!queue.tryPush(3), "第 3 条被拒绝（不阻塞、不扩容）");
    check(queue.size() == 2, "容量没有被突破");

    std::vector<int> batch;
    const std::size_t n = queue.popBatch(batch, 1, 0);
    check(n == 1 && batch.size() == 1 && batch[0] == 1, "popBatch 遵守 maxCount");

    queue.close();
    check(!queue.tryPush(4), "close 后写入被拒绝");
    int value = 0;
    check(queue.pop(value, 0), "close 后仍可取走剩余元素");
    check(!queue.pop(value, 0), "取空后返回 false");
}

void testRingBufferWrap()
{
    std::printf("[9] RingBuffer：写满覆盖最旧，快照顺序正确\n");
    mb::RingBuffer<int> ring(3);
    for (int i = 1; i <= 5; ++i) ring.push(i);
    const std::vector<int> snapshot = ring.snapshot();
    check(snapshot.size() == 3, "容量保持 3");
    check(snapshot[0] == 3 && snapshot[1] == 4 && snapshot[2] == 5, "保留的是最新 3 个（旧 → 新）");
}

}  // namespace

int main()
{
    std::printf("=== ModbusMonitor fault injection tests ===\n");
    testSplitDelivery();
    testMergedFrames();
    testGarbagePrefix();
    testInvalidLength();
    testMaxAdmissibleLength();
    testCrcVectors();
    testExceptionPdu();
    testBoundedQueue();
    testRingBufferWrap();

    std::printf("\n%d checks, %d failed\n", g_checked, g_failed);
    return g_failed == 0 ? 0 : 1;
}
