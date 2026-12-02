#ifndef MOTIONKEYMAP_H
#define MOTIONKEYMAP_H

#include <QList>
#include <QString>

#include "ProtocolHandle.h"

// ============================================================================
// 按钮映射表(2026-12-01 引入)
//
// 要解决什么: 同一块板子、同一套固件, 换一台机器后客户对"哪个键叫什么、按下去
// 该往哪走"的说法常常是另一套。2026-12 这一台就是 90° 转过来的:
//   · 代码里的 pbUp  , 老叫法"上", 现场要叫"向前", 但真正要跑的动作是 MotionRight;
//   · pbDown → "向后" → MotionLeft; pbLeft → "向左" → MotionUp;
//     pbRight → "向右" → MotionDown; 聚拢→聚合, 振散→分散,
//     垂直居中→前后收拢, 水平居中→左右收拢(动作不变)。
//
// 为什么不在每个下发点写 if: 协议索引、参数分组([MotionXxx])、脱机整包顺序、
// 聚拢序列找 H/V、G1/G2 找按钮, 全都以"动作键"为准。所以映射只做一件事 ——
// 决定"哪个界面键 = 哪个动作键", 之后所有下游逻辑按动作键自然走, 一行都不用改。
// (参数跟着动作走: 按"向前"发下去的是 [MotionRight] 那组电压/频率/角度, 这是对的 ——
//  现场调的是"这台机器往右走需要多少电压", 不是"那个键原来叫什么")
//
// 配置放 exe 同级的 MotionKeyMap.ini(不编进 exe): 换机器只改这个文件, 不重新编译。
// 文件不存在/写坏时回落到出厂映射(等于老行为), 现场不会因为少带一个文件就动不了。
//
// 格式见 MotionKeyMap.ini 里的注释, 一行一个界面槽位:
//     pbUp = MotionRight | 向前 | up
//           动作键        └ 现场叫法(可省)   └ 图标名(可省, 默认沿用槽位原图标)
// 动作键两种写法都认: "MotionRight"/"right"(不分大小写) 或协议索引 "4"(1 上 2 下
// 3 左 4 右 5 聚拢 6 水平居中 7 垂直居中 8 分散 9 翻面)。
// ============================================================================
class MotionKeyMap
{
public:
    // 一条映射: 界面槽位 ↔ 动作键 + 现场叫法 + 图标
    struct Binding
    {
        QString qstrButton;     // 界面槽位 = .ui 里的控件名(pbUp/pbDown/...), 固定不变
        QString qstrMotion;     // 动作键 = 参数分组名 = [MotionXxx] 的组名
        GeneralMotion::MotionParams::MotionIndex eMotion;   // 动作(决定协议索引与相位)
        QString qstrName;       // 现场叫法: 按钮 tooltip / 辅助名称 / G1G2 下拉框
        QString qstrIcon;       // 图标名: style/icons/<名字>_{48,96}.png
    };

    // 单例。首次取用时按 DefaultPath() 载入一次(测试可以先自己 Load() 指定文件)
    static MotionKeyMap &getInstance(void);

    // 载入映射文件。qstrPath 为空 = 用 DefaultPath()(环境变量优先, 其次 exe 同级)。
    // 文件不存在/解析失败时保持出厂映射并打警告 —— 任何情况下都返回一套完整映射。
    void Load(const QString &qstrPath = QString());

    // 9 个界面槽位, 顺序固定 pbUp/pbDown/pbLeft/pbRight/pbGather/pbHCentered/
    // pbVCentered/pbDisperse/pbFlip(缺配置的槽位也在, 取出厂绑定)
    const QList<Binding> &Bindings(void) const { return m_lstBindings; }

    // 按界面槽位名(objectName)查一条绑定, 找不到返回 nullptr
    const Binding *FindByButton(const QString &qstrButton) const;

    // 动作 → 现场叫法(G1/G2 下拉框用)。未知动作返回 qstrFallback
    QString DisplayName(const GeneralMotion::MotionParams::MotionIndex eMotion,
                        const QString &qstrFallback = QString()) const;

    // 动作 → 动作键名("MotionUp"..."MotionFlip"), 未知返回空串
    QString MotionKey(const GeneralMotion::MotionParams::MotionIndex eMotion) const;

    bool IsFromFile(void) const { return m_bFromFile; }
    QString SourcePath(void) const { return m_qstrSourcePath; }

    // 出厂叫法(与 .ui 里按钮的中文标题一致): 上/下/左/右/聚拢/水平居中/垂直居中/振散/翻面
    static QString DefaultName(const GeneralMotion::MotionParams::MotionIndex eMotion);

    // 映射文件的默认路径: 环境变量 FLEXCONTROL_MOTION_KEYMAP(自测用) > exe 同级
    static QString DefaultPath(void);

    // 动作键文本 → 动作。认 "MotionRight" / "right"(不分大小写) / 协议索引 "4"
    static bool MotionFromKey(const QString &qstrKey,
                              GeneralMotion::MotionParams::MotionIndex *pMotion);

private:
    MotionKeyMap() = default;

    void LoadDefaults(void);

    QList<Binding> m_lstBindings;
    bool m_bFromFile = false;
    bool m_bLoaded = false;
    QString m_qstrSourcePath;
};

#endif // MOTIONKEYMAP_H
