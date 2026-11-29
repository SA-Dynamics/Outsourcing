#ifndef CONNECTIVEHANDLE_H
#define CONNECTIVEHANDLE_H

#include <QObject>
#include <QTimer>
#include <QMap>
#include <QVector>
#include <QByteArray>
#include "generalprotocol.h"

// 通信处理基类: 承载与传输方式无关的公共业务
//   - 指令队列(心跳/运动/停止)的发送、应答匹配、超时检测
//   - 协议帧接收状态机
// 线程模型: 本对象被 moveToThread 到独立工作线程, 所有队列/定时器操作都发生在
// 该线程内, 无任何跨线程数据访问(不使用 QtConcurrent, 从根源上避免数据竞争
// 与对象生命周期问题)
//
// 子类只需实现传输层三件套:
//   OpenChannel / CloseChannel / WriteData
// 并在收到原始字节流时调用 FeedReceivedBytes()
class ConnectiveHandle : public QObject
{
    Q_OBJECT

public:
    explicit ConnectiveHandle(QObject *parent = nullptr);
    ~ConnectiveHandle() override;

public slots:
    void SendMotionCommand(const QByteArray &qbtData, const QByteArray &qbtRespond);
    void SendStopMotionCommand();

    // 料仓: 运动完成后下位机才回帧(与振动盘同语义), 超时按时长+冗余计算
    void SendBinMotionCommand(const QByteArray &qbtData, const QByteArray &qbtRespond);
    void SendBinStopMotionCommand();

    // 光源: 开启后 1s 内必须收到下位机完成反馈
    void SendLightOnCommand(const QByteArray &qbtData, const QByteArray &qbtRespond);
    void SendLightOffCommand(const QByteArray &qbtData, const QByteArray &qbtRespond);

    // 保存IP: 帧内已含目标 IP, 应答由引擎按命令码 0x10 单独匹配
    // 结果通过 sigSaveIpResult 回传(1=成功, 0=失败, -1=超时)
    void SendSaveIpCommand(const QByteArray &qbtData);

    // 获取IP: 无参数, 应答由引擎按命令码 0x12 单独匹配
    // 结果通过 sigGetIpResult 回传(成功为 "x.x.x.x", 空串=超时)
    void SendGetIpCommand(void);

    // 获取电压: 无参数, 应答由引擎按命令码 0x14 单独匹配
    // 结果通过 sigGetVoltageResult 回传(电压x10, 原始整型; 超时静默不上报)
    void SendGetVoltageCommand(void);

    // 获取固件参数(0x15): 无参数, 应答 0x16 是 49 字节变长内容, 按命令码匹配
    // 结果通过 sigGetKeyParamsResult 回传(状态 + 48 字节裸数据)
    void SendGetKeyParamsCommand(void);

    // 保存固件参数(0x17): 帧由界面按 GeneralProtocol 组好(49 字节数据域),
    // 应答 0x18 只有 1 字节(0=成功 1=失败), 同样按命令码匹配
    // 结果通过 sigSaveKeyParamsResult 回传(1=成功 0=失败 -1=超时)
    void SendSaveKeyParamsCommand(const QByteArray &qbtData);

    // 获取固件版本(0x19): 无参数, 应答 0x1A 为 3 字节(major/minor/patch),
    // 按命令码 + 长度匹配。连接成功后由 ControlWidget 投递一次, 不周期轮询。
    // 结果通过 sigGetFirmwareVersionResult 回传(空串 = 超时/旧固件不支持)
    void SendGetFirmwareVersionCommand(void);

    // ---- 脱机控制参数(2026-11-29 二十九次, 协议第 14/15 节) ----
    // 整包 274 字节, 超过下位机单帧 64 字节的上限, 所以拆成 6 个 52 字节的包,
    // 由引擎逐包投递: 收到上一包的应答才发下一包, 一次只有一个包在飞。
    // 这样串口/网口的应答队列天然对齐, 不需要额外的窗口/重传逻辑。
    // 整包必须由调用方(ControlPanel::ExportControlParamsBlob)组好,
    // 引擎不碰参数语义, 只负责切包、串包、超时。
    void SendOfflineSaveStart(const QByteArray &qbtBlob);
    void SendOfflineReadStart(void);

    // 线程收尾: 在对象所属线程内停止全部定时器并关闭底层通道
    // 由 QThread::finished 直接触发(同线程直连执行), 避免跨线程 killTimer 警告
    void Shutdown(void);

signals:
    void sigSetUpConnective(const QString &qstrInfo);
    void sigConnectiveState(const bool &bState);
    void sigHeartBeatUnnormal();
    void sigMotionRespondUnnormal();
    void sigBinMotionRespondUnnormal();
    void sigLightRespondUnnormal();
    // 光源关闭完成(含保持时间到的自发帧): u8Index 1~4 对应 A~D, 0=全关
    void sigLightOffFinish(const uint8_t &u8Index);
    void sigMotionTerminate();

    // 保存IP结果: 1=下位机写入成功, 0=下位机写入失败, -1=应答超时
    // 下位机保存成功后会延时重启, 所以收到 0/1 之后连接随时可能断开
    void sigSaveIpResult(const int &iResult);

    // 获取IP结果: 成功为点分十进制字符串, 空串=应答超时
    void sigGetIpResult(const QString &qstrIp);

    // 获取电压结果: 电压x10 原始整型(如 241 = 24.1V), 由界面自行换算显示
    void sigGetVoltageResult(const quint16 &u16VoltX10);

    // 获取固件参数结果:
    //   u8Status = 0       下位机 Flash 里有有效参数(内容即 Flash 值)
    //   u8Status = 非 0    下位机 Flash 无效, 回的是固件默认值
    //   u8Status = 0xFF    应答超时, qbtData 为空
    //   qbtData          协议 0x16 数据域里的 48 字节(12 个 float 大端), 由界面自行解码
    void sigGetKeyParamsResult(const quint8 &u8Status, const QByteArray &qbtData);

    // 保存固件参数结果: 1=下位机写入 Flash 成功, 0=写入失败, -1=应答超时
    void sigSaveKeyParamsResult(const int &iResult);

    // 获取固件版本结果: "主.次.修订"(如 "0.1.0");
    // 空串 = 应答超时或下位机没实现 0x19(旧固件), 界面显示 "--"
    void sigGetFirmwareVersionResult(const QString &qstrVersion);

    // 脱机参数保存结果(0x51/0x52):
    //   iResult    1=下位机写入 Flash 成功, 0=下位机回失败, -1=应答超时
    //   iTotalPkts 本次一共要发几包(当前 6)
    //   iDonePkts  已完成(已应答)的包数, 用来告诉用户卡在第几包
    void sigOfflineSaveResult(const int &iResult, const int &iTotalPkts, const int &iDonePkts);

    // 脱机参数读取结果(0x53/0x54):
    //   iResult  1=读回整包, 0=下位机回失败(索引越界等), -1=应答超时
    //   qbtBlob  读回的整包(274 字节, 含头部时间戳与结尾校验); 失败时为空
    // 校验和不在引擎里做: 整包格式属于界面层, 由 ControlPanel 验
    void sigOfflineReadResult(const int &iResult, const QByteArray &qbtBlob);

protected:
    // 打开连接(串口/TCP), 成功返回 true, 失败返回 false
    virtual bool OpenChannel(const QString &qstrInfo) = 0;

    // 关闭连接并释放传输层资源
    virtual void CloseChannel() = 0;

    // 底层写一段完整数据, 返回是否成功(失败时引擎会在下个周期重试)
    virtual bool WriteData(const QByteArray &qbtData) = 0;

    // 子类在收到原始数据时调用(QSerialPort::readyRead / QTcpSocket::readyRead)
    void FeedReceivedBytes(const QByteArray &qbtRaw);

    bool IsChannelOpen(void) const { return m_bChannelOpen; }

private slots:
    // 统一连接入口: sigSetUpConnective -> OpenChannel -> 启动引擎
    void SetupConnective(const QString &qstrInfo);

    // 10ms 引擎: 未发队首发出/已发队首等待应答或超时
    void OnEngineTick(void);

    // 1s 心跳发送
    void OnHeartBeatTick(void);

    // 接收帧超时, 解析状态复位
    void OnParseRecvTimeout(void);

private:
    void RecvMessageHandle(void);
    void ResetQueues(void);

private:
    enum ParseState
    {
        WaitHeader1, WaitHeader2, WaitCmd, WaitLength, WaitData,
        WaitCheckSum1, WaitCheckSum2, WaitTail1, WaitTail2
    };

    enum class SendCmdType { HeartBeat, MotionCmd, StopMotion,
                             BinMotion, BinStopMotion, LightOn, LightOff, SaveIp, GetIp,
                             GetVoltage, GetKeyParams, SaveKeyParams, GetFwVersion,
                             OfflineSave, OfflineRead };

    // 脱机参数事务的当前形态: 同一时刻只允许一次保存或一次读取
    enum class OfflineXfer { None, Save, Read };
    OfflineXfer m_eOfflineXfer = OfflineXfer::None;
    QByteArray m_qbtOfflineBlob;      // Save = 待发整包; Read = 已收整包
    quint8 m_u8OfflinePktIndex = 0;   // 当前包索引(0 基)
    quint8 m_u8OfflinePktTotal = 0;   // 本次共几包
    quint8 m_u8OfflinePktResult = 0xFF;// 最近一包应答结果(0x52 结果 / 0x54 状态)
    quint8 m_u8OfflinePktRespIndex = 0;// 0x54 回带的包索引, 用来挡住迟到的旧应答
    QByteArray m_qbtOfflinePktData;   // 0x54 回带的载荷
    void QueueOfflineSavePacket(void);   // 把当前索引这一包组帧入队
    void QueueOfflineReadPacket(void);
    void ResetOfflineTransfer(void);     // 清事务状态(不动队列)


    struct SendCmdStruct
    {
        bool bRespond;                          // 已收到匹配应答
        bool bSent;                             // 已完成底层发送
        uint32_t u32ExpectedRespondTimeThresh;  // 应答超时阈值 ms
        qint64 i64StartTime;                    // 发出时刻 ms
        QByteArray qbtSend;
        QByteArray qbtRespond;
    };

    ParseState m_eParseRecvState = WaitHeader1;
    QByteArray m_qbtRecvData;
    QVector<QByteArray> m_qvecRecvBuffer;

    QMap<SendCmdType, QVector<SendCmdStruct>> m_qmapSendBuffer;
    QTimer *m_pHeartBeatTimer;
    QTimer *m_pEngineTimer;
    QTimer *m_pParseRecvTimer;

    bool m_bChannelOpen;
    ProtocolHandle *m_pProtocol;

    // 保存IP 应答里解析出来的结果字节(1=成功, 0=失败), 由接收匹配写入、
    // 引擎在收到应答后随 sigSaveIpResult 一起发出
    bool m_bSaveIpSuccess = false;

    // 获取IP 应答里解析出来的 IP 字符串, 由接收匹配写入、
    // 引擎在收到应答后随 sigGetIpResult 一起发出
    QString m_qstrGetIpValue;

    // 获取电压 应答里解析出来的 电压x10 整型, 由接收匹配写入、
    // 引擎在收到应答后随 sigGetVoltageResult 一起发出
    quint16 m_u16VoltageX10 = 0;

    // 获取固件参数 应答里解析出来的状态字节与 48 字节裸数据,
    // 由接收匹配写入、引擎在收到应答后随 sigGetKeyParamsResult 一起发出
    quint8 m_u8GetKeyStatus = 0xFF;
    QByteArray m_qbtGetKeyData;

    // 保存固件参数 应答里解析出来的结果(0=成功 1=失败),
    // 由接收匹配写入、引擎在收到应答后换算成 1/0 随 sigSaveKeyParamsResult 发出
    bool m_bSaveKeyOk = false;

    // 获取固件版本 应答里解析出来的三个字节, 由接收匹配写入、
    // 引擎在收到应答后格式化成 "主.次.修订" 随 sigGetFirmwareVersionResult 发出
    quint8 m_u8FwVersionMajor = 0;
    quint8 m_u8FwVersionMinor = 0;
    quint8 m_u8FwVersionPatch = 0;
};

#endif // CONNECTIVEHANDLE_H
