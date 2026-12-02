#ifndef CONTROLWIDGET_H
#define CONTROLWIDGET_H

#include <QWidget>
#include <QThread>
#include <QDialog>
#include <QPixmap>
#include <QStringList>
#include <QDateTime>
#include "controlpanel.h"
#include "rs485handle.h"
#include "tcphandle.h"
#include "ProtocolHandle.h"

QT_BEGIN_NAMESPACE
namespace Ui { class ControlWidget; }
class QUdpSocket;
class QTimer;
class QCloseEvent;
class QSizeGrip;
class QLabel;
QT_END_NAMESPACE

class ControlWidget : public QWidget
{
    Q_OBJECT

public:

    enum class ConnectObject
    {
        ObjectNone,
        ObjectTCP,
        Object485
    };
    Q_ENUM(ConnectObject)

    ControlWidget(QWidget *parent = nullptr);
    ~ControlWidget();

    // 铺满当前屏幕可用区(不含任务栏)。窗口去掉了系统边框后, showMaximized()
    // 会把任务栏一起盖住, 所以最大化统一走自绘标题栏的 availableGeometry 逻辑
    void MaximizeToScreen(void);

    // 刷「状态」卡片里的固件版本号。连接成功后由 0x19/0x1A 事务调一次(只读一次, 不轮询);
    // 传空串按 "--" 显示 —— 断连、应答超时、或下位机是没实现 0x19 的旧固件都走这条。
    void SetFirmwareVersion(const QString &qstrVersion);

    // ---- 系统状态(右下角第二行的三态灯)对外的两个口子(2026-12-01 三十二次) ----
    // 现在唯一的异常源是心跳丢失(窗口内部自己报)。以后接新的异常检测手段(超温、
    // 通信 CRC 连续错误、下位机故障码、料仓缺料……)时, 只要:
    //   ① 在这里加一位; ② 检测到的地方调 RaiseSystemFault(那一位);
    // 灯的计算/优先级/文案全在内部一处完成, 调用方不用关心"现在该点哪个颜色"。
    // 多个异常是**或**的关系: 任意一位置位就是红。
    enum SystemFault : quint32
    {
        SystemFaultNone          = 0u,
        SystemFaultHeartBeatLost = 1u << 0    // 心跳丢失
    };

    void RaiseSystemFault(const quint32 u32Fault);   // 置位(或)并立即刷新
    void ClearSystemFaults(void);                   // 清全部位并立即刷新

protected:
    // 关闭窗口(点 X / Alt+F4 / 任务栏关闭)统一在这里做退出确认:
    // 连接中退出会断开下位机通信, 动作执行中退出则下位机仍按原指令跑完,
    // 都必须让用户明确知情后再退出
    void closeEvent(QCloseEvent *event) override;

    // 无边框窗口没有系统画的 1px 边框, 自己补一圈, 否则窗口和桌面背景糊在一起
    void paintEvent(QPaintEvent *event) override;
    // 右下角 QSizeGrip 的定位(无边框窗口失去系统缩放边框, 靠它保留缩放能力)
    void resizeEvent(QResizeEvent *event) override;

private slots:
    void on_pbUpdatePort_clicked();
    void on_leIP_textChanged(const QString &arg1);
//    void OnMotionButtonClicked(const MotionIndex &eIndex);

    void on_pbTCPConnect_clicked();
    void OnConnectiveState(const bool &bState);

    void on_pbTCPDisconnect_clicked();

    void on_pbRS485Connect_clicked();

    void on_pbRS485Disconnect_clicked();

    void OnConnectiveUnnormal(const QString &qstrName);

    void on_pbOpenMode_clicked();

    void on_pbSaveMode_clicked();

    void on_pbSaveModeAs_clicked();

    void on_pbNewMode_clicked();

    void on_pbControl2Mode_clicked();

    void on_pbMode2Control_clicked();

    void on_pbSaveIP_clicked();

    // 保存IP 的应答结果: 1=成功 0=失败 -1=超时(来自通信工作线程)
    void OnSaveIpResult(const int &iResult);

    void on_pbGetIP_clicked();

    // 获取IP 的应答结果: 成功为点分十进制字符串, 空串=超时(来自通信工作线程)
    void OnGetIpResult(const QString &qstrIp);

    // UDP 发现路径: 收到下位机单播应答 / 广播超时
    void OnUdpGetIpReadyRead();
    void OnUdpGetIpTimeout();

    // 电压周期查询: 2s 一次, 连接后自动开始, 断开停止
    void OnVoltageQueryTick();
    // 电压应答: 电压x10, 换算为 V 显示到 leVoltage(系数由下位机换算, 这里除 10)
    void OnVoltageResult(const quint16 &u16VoltX10);

    // 固件版本应答(0x1A→"主.次.修订"): 空串 = 超时/旧固件不支持, 标签回到 "--"
    void OnFirmwareVersionResult(const QString &qstrVersion);

    // ---- 脱机控制参数(2026-11-29 二十九次, 协议第 14/15 节) ----
    // 主界面「配置数据」左边的两个键: 把主界面各控制按钮的参数整包存进下位机 Flash,
    // 或把它读回来覆盖界面参数。整包 274 字节, 由 ControlPanel 编解码、
    // ConnectiveHandle 拆成 6 个 52 字节的包逐包投递(见两处注释)。
    void on_pbSaveControlParams_clicked();
    void on_pbLoadControlParams_clicked();
    // 保存结果: 1=下位机写 Flash 成功 / 0=下位机回失败 / -1=应答超时;
    // iTotalPkts 共几包, iDonePkts 已完成几包 —— 失败时告诉用户卡在第几包
    void OnOfflineSaveResult(const int &iResult, const int &iTotalPkts, const int &iDonePkts);
    // 读取结果: 1=成功(qbtBlob 为 274 字节整包) / 0=下位机回失败 / -1=超时
    void OnOfflineReadResult(const int &iResult, const QByteArray &qbtBlob);

signals:
    // 脱机控制参数事务的入口: 界面线程组好整包后发信号, 通信对象在自己的线程里
    // 逐包组帧投递(直接调用它的方法是跨线程的, 必须走信号/队列)
    void sigOfflineSaveStart(const QByteArray &qbtBlob);
    void sigOfflineReadStart(void);

private:
    Ui::ControlWidget *ui;
    ConnectiveHandle *m_ConnectiveHandler;
    QThread *m_pConnectiveThread;
    ControlPanel *m_pControlWidget;
    ControlPanel *m_pModeWidget;
    // 两个面板共用的一份"运动序列"状态(计数/聚拢保持/节奏快照/owner),
    // 由上面两个面板各持一个指针(见 ControlPanel::UseSharedSequence)
    ControlPanel::MotionSequenceState m_motionSequence;
    ConnectObject m_eConnectObject;

    // 保存IP 事务: 指令发出后置位, 收到结果(或断连)后清零,
    // 用来忽略非本次操作产生的迟到应答
    bool m_bSaveIpPending;
    QString m_qstrSaveIpPending;

    // 获取IP 事务: 语义同上(TCP 路径与 UDP 广播路径共用, 防迟到应答)
    bool m_bGetIpPending;

    // UDP 发现(未连接时获取 IP): 套接字收应答, 单发定时器做超时
    QUdpSocket *m_pGetIpUdpSocket;
    QTimer *m_pGetIpUdpTimer;

    // 电压周期查询定时器(2s): 连接成功启动, 断开/心跳丢失停止
    QTimer *m_pVoltageTimer = nullptr;

    QDialog *m_pConfigDialog = nullptr;

    // 无边框窗口的右下角缩放握把(系统边框已去掉, 缩放能力靠它保留)
    QSizeGrip *m_pSizeGrip = nullptr;

    // ---- 右下角"状态"卡片: 一行 = 电压 + 三盏状态点 + 两个版本号(2026-11-25 十四次) ----
    // 圆点图由 build-check/make_status_dot.cpp 从 image/灰色圆.png、image/绿色圆.png
    // 生成(灰=空闲 / 绿=运行), 逻辑尺寸 16px, 与这一行的 12px 文字等高。
    // 卡片是 .ui 里 groupBox_3 的 gridLayout_18: 原来的「电压(V)」那一行(gridLayout_17)
    // 被整块搬进新建的 StatusLampRow, 后面依次挂 3 个状态点 + 2 个版本号,
    // 上下各一个 Expanding 弹簧让这一行在卡片里垂直居中(.ui 本身不动)。
    enum StatusLampIndex
    {
        StatusLampConnect = 0,   // 连接: 链路建立=绿; 未连接(含心跳丢失后拆链)=灰
        StatusLampMotion,        // 振动盘运动: 任一运动(单条/G1/G2/交替序列)执行中=绿
        StatusLampBin,           // 料仓运动: 运动中=绿; 空闲=灰
        StatusLampCount
    };

    QList<QLabel *> m_lstStatusLamps;
    QPixmap m_pmStatusOff;
    QPixmap m_pmStatusOn;
    QLabel *m_pLabelFirmwareVersion = nullptr;          // 固件版本号(暂为 "--")
    void BuildStatusLamps(void);                        // 构造期一次性把这一行建出来
    void SetStatusLamp(const int iIndex, const bool bOn);   // 换图 + 刷新 tooltip

    // ---- 第二行「系统状态」: 灰 / 绿 / 红 三态(2026-12-01 三十二次) ----
    // 语义只有一句: 没连上=灰, 连上且没异常=绿, 只要有一个异常=红。
    // 异常用"位"表示并按**或**合成(m_u32SystemFaults), 位的定义与上报接口在类首
    // public 区(SystemFault / RaiseSystemFault / ClearSystemFaults) —— 以后加新异常
    // 只加位和上报点, 灯的判定逻辑不用动。
    //
    // 为什么异常要"锁存"到下次连接成功(而不是跟着链路一起回灰):
    //   当前唯一的异常"心跳丢失"会立刻把链路拆掉, 若红点也随链路回灰, 红色只会在
    //   错误弹窗那几秒里闪一下, 事后没人知道刚才断的原因是异常。所以:
    //   连接成功 → 清异常转绿; 用户主动断开 → 清异常转灰; 异常断链 → 红点留着。
    QLabel *m_pLampSystem = nullptr;            // 三态圆点
    QLabel *m_pLabelSystemState = nullptr;      // 灯后面的短文案(未连接/正常/异常)
    QPixmap m_pmStatusAlarm;                    // 红点(status_alarm_*)
    quint32 m_u32SystemFaults = SystemFaultNone;    // 异常位, 或运算合成
    bool m_bLinkConnected = false;              // 只看"链路是否建立", 不看心跳
    void RefreshSystemStateLamp(void);          // 唯一的灯/文案刷新点

    void ApplyConfiguration(const bool bSave);
    void SetConnectSlot(const bool bSet);
    void CloseConnection(void);

    // ---- 脱机控制参数事务状态(2026-11-29 二十九次) ----
    // 一次只允许一个事务在跑: 拆包传输是"逐包等应答"的串行过程, 两个事务交错
    // 会把引擎里的索引状态搅乱, 所以两个键在事务期间一起置灰。
    // pending 标志同时用来丢弃上一轮迟到的结果帧(与保存 IP 的做法一致)。
    bool m_bOfflineSavePending = false;
    bool m_bOfflineReadPending = false;
    // 本次保存写进包里的时刻(成功弹窗直接用它, 不去再取一次"现在" ——
    // 那可能与真正写进 Flash 的秒数差 1 秒, 用户核对时反而生疑)
    QDateTime m_dtOfflineSaveTime;
    // 事务期间两个键的最终使能 = 未在事务中(可用性由点击时的连接检查兜底,
    // 与"保存IP"一致: 断连时给出明确提示, 而不是让用户对着灰键猜原因)
    void UpdateOfflineButtons(void);
    // 断连/退出时清理: 应答不会再来, 键必须放开, 否则重连后永远点不动
    void ResetOfflineUiState(void);
    // 取哪一份面板的参数: "配置数据"窗口开着时用户在编辑的是 m_pModeWidget,
    // 只读写运行页那份会让窗口里的编辑值被悄悄丢掉
    ControlPanel *OfflineParamPanel(void) const;
    bool IsOfflineLinkReady(void) const;
};
#endif // CONTROLWIDGET_H
