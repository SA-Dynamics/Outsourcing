#include "motionkeymap.h"

#include <QCoreApplication>
#include <QDebug>
#include <QFile>
#include <QSettings>
#include <QStringList>
#include <QVector>

namespace
{
using MotionIndex = GeneralMotion::MotionParams::MotionIndex;

// ---- 出厂表: 动作键 + 出厂叫法(与 .ui 里按钮的中文标题一致) ----
struct MotionDef
{
    const char *pKey;      // 参数分组名 = 动作键
    MotionIndex eMotion;
    const char *pName;     // 出厂叫法
};

const MotionDef s_aMotionDefs[] =
{
    { "MotionUp",        MotionIndex::MotionUp,        "上" },
    { "MotionDown",      MotionIndex::MotionDown,      "下" },
    { "MotionLeft",      MotionIndex::MotionLeft,      "左" },
    { "MotionRight",     MotionIndex::MotionRight,     "右" },
    { "MotionGather",    MotionIndex::MotionGather,    "聚拢" },
    { "MotionHCentered", MotionIndex::MotionHCentered, "水平居中" },
    { "MotionVCentered", MotionIndex::MotionVCentered, "垂直居中" },
    { "MotionDisperse",  MotionIndex::MotionDisperse,  "振散" },
    { "MotionFlip",      MotionIndex::MotionFlip,      "翻面" },
};

// ---- 界面槽位(.ui 里的控件名, 顺序与上面的出厂表一一对应) + 槽位原图标 ----
// 顺序即出厂映射: pbUp=MotionUp ... pbFlip=MotionFlip
struct SlotDef
{
    const char *pButton;
    const char *pIcon;
};

const SlotDef s_aSlotDefs[] =
{
    { "pbUp",        "up" },
    { "pbDown",      "down" },
    { "pbLeft",      "left" },
    { "pbRight",     "right" },
    { "pbGather",    "gather" },
    { "pbHCentered", "hcentered" },
    { "pbVCentered", "vcentered" },
    { "pbDisperse",  "disperse" },
    { "pbFlip",      "flip" },
};

constexpr int kSlotCount = static_cast<int>(sizeof(s_aSlotDefs) / sizeof(s_aSlotDefs[0]));

const char *const kpstrMapGroup = "Map";
const char *const kpstrEnvPath = "FLEXCONTROL_MOTION_KEYMAP";
const char *const kpstrMapFileName = "/MotionKeyMap.ini";

// 动作 → 出厂表里的那一条, 未知返回 nullptr
const MotionDef *FindMotionDef(const MotionIndex eMotion)
{
    for (const MotionDef &Def : s_aMotionDefs)
    {
        if (Def.eMotion == eMotion)
        {
            return &Def;
        }
    }

    return nullptr;
}

// 动作键文本 → 动作: "MotionRight" / "right"(不分大小写) / 协议索引 "4"
bool ResolveMotionToken(const QString &qstrToken, MotionIndex *pMotion)
{
    if (pMotion == nullptr)
    {
        return false;
    }

    const QString qstrText = qstrToken.trimmed();

    if (qstrText.isEmpty())
    {
        return false;
    }

    // ① 协议索引写法(1~9): 现场工程师手里多半是协议文档, 直接抄索引不容易错
    bool bIsIndex = false;
    const int iIndex = qstrText.toInt(&bIsIndex);
    if (bIsIndex)
    {
        if (iIndex >= 1 && iIndex <= kSlotCount)
        {
            *pMotion = s_aMotionDefs[iIndex - 1].eMotion;
            return true;
        }

        return false;
    }

    // ② 动作键写法: 去掉可省的 "Motion" 前缀, 后段不分大小写比较
    QString qstrShort = qstrText;
    if (qstrShort.startsWith(QStringLiteral("Motion"), Qt::CaseInsensitive))
    {
        qstrShort = qstrShort.mid(6);
    }

    for (const MotionDef &Def : s_aMotionDefs)
    {
        const QString qstrKey = QString::fromLatin1(Def.pKey);
        const QString qstrKeyShort = qstrKey.mid(6);        // 去掉 "Motion"

        if (qstrShort.compare(qstrKey, Qt::CaseInsensitive) == 0
            || qstrShort.compare(qstrKeyShort, Qt::CaseInsensitive) == 0)
        {
            *pMotion = Def.eMotion;
            return true;
        }
    }

    return false;
}
}

MotionKeyMap &MotionKeyMap::getInstance(void)
{
    static MotionKeyMap sInstance;

    if (!sInstance.m_bLoaded)
    {
        sInstance.Load();
    }

    return sInstance;
}

QString MotionKeyMap::DefaultPath(void)
{
    // 环境变量优先: 自测/多份映射并存时用它指一个具体文件, 不用把 ini 放进 exe 目录
    const QByteArray qbtEnv = qgetenv(kpstrEnvPath);

    if (!qbtEnv.isEmpty())
    {
        return QString::fromLocal8Bit(qbtEnv);
    }

    return QCoreApplication::applicationDirPath() + QString::fromLatin1(kpstrMapFileName);
}

void MotionKeyMap::LoadDefaults(void)
{
    m_lstBindings.clear();

    for (int i = 0; i < kSlotCount; i++)
    {
        const SlotDef &Slot = s_aSlotDefs[i];
        const MotionDef &Motion = s_aMotionDefs[i];

        Binding sBinding;
        sBinding.qstrButton = QString::fromLatin1(Slot.pButton);
        sBinding.qstrMotion = QString::fromLatin1(Motion.pKey);
        sBinding.eMotion = Motion.eMotion;
        sBinding.qstrName = QString::fromUtf8(Motion.pName);
        sBinding.qstrIcon = QString::fromLatin1(Slot.pIcon);

        m_lstBindings.append(sBinding);
    }
}

void MotionKeyMap::Load(const QString &qstrPath)
{
    LoadDefaults();

    m_bLoaded = true;
    m_bFromFile = false;
    m_qstrSourcePath = qstrPath.trimmed().isEmpty() ? DefaultPath() : qstrPath.trimmed();

    if (m_qstrSourcePath.isEmpty() || !QFile::exists(m_qstrSourcePath))
    {
        // 不是错误: 出厂映射就是老行为, 现场少带一个文件也能干活
        qInfo() << "[MotionKeyMap] 未找到按钮映射文件, 使用出厂映射(上/下/左/右/聚拢/水平居中/垂直居中/振散/翻面):"
                << m_qstrSourcePath;
        return;
    }

    QSettings Settings(m_qstrSourcePath, QSettings::IniFormat);
    Settings.setIniCodec("UTF-8");

    Settings.beginGroup(QString::fromLatin1(kpstrMapGroup));
    const QStringList lstKeys = Settings.childKeys();

    if (lstKeys.isEmpty())
    {
        Settings.endGroup();
        qWarning() << "[MotionKeyMap] 映射文件里没有 [Map] 段或全是注释, 使用出厂映射:" << m_qstrSourcePath;
        return;
    }

    // 先读出"界面槽位 → 想改成什么", 全部校验通过后才落到 m_lstBindings ——
    // 半套配置(改了一半、写错一半)不会把界面搞成一半新一半旧
    struct Override
    {
        MotionIndex eMotion = MotionIndex::MotionUp;
        QString qstrName;
        QString qstrIcon;
    };

    QVector<Override> lstOverrides(kSlotCount);
    QVector<int> lstHasOverride(kSlotCount, 0);
    bool bAnyAccepted = false;

    for (const QString &qstrButton : lstKeys)
    {
        const QString qstrValue = Settings.value(qstrButton).toString().trimmed();

        // 找槽位: 配置里写了不存在的控件名时忽略(可能是另一版界面留下的文件)
        int iSlot = -1;
        for (int i = 0; i < kSlotCount; i++)
        {
            if (qstrButton == QString::fromLatin1(s_aSlotDefs[i].pButton))
            {
                iSlot = i;
                break;
            }
        }

        if (iSlot < 0)
        {
            qWarning() << "[MotionKeyMap] 未知的界面槽位, 已忽略:" << qstrButton << "=" << qstrValue;
            continue;
        }

        // 值 = 动作键 | 现场叫法(可省) | 图标名(可省)
        const QStringList lstParts = qstrValue.split('|');

        MotionIndex eMotion = MotionIndex::MotionUp;
        if (!ResolveMotionToken(lstParts.value(0), &eMotion))
        {
            qWarning() << "[MotionKeyMap] 动作键无法识别, 该槽位保持出厂映射:"
                       << qstrButton << "=" << qstrValue;
            continue;
        }

        Override sOverride;
        sOverride.eMotion = eMotion;
        sOverride.qstrName = lstParts.value(1).trimmed();
        sOverride.qstrIcon = lstParts.value(2).trimmed();

        lstOverrides[iSlot] = sOverride;
        lstHasOverride[iSlot] = 1;
        bAnyAccepted = true;
    }

    Settings.endGroup();

    if (!bAnyAccepted)
    {
        qWarning() << "[MotionKeyMap] 映射文件里没有一条可用记录, 使用出厂映射:" << m_qstrSourcePath;
        return;
    }

    // 落到绑定表。名字缺省时跟随新动作的出厂叫法(改了动作却没写名字, 至少不会还挂着老名字);
    // 图标缺省时沿用槽位原图标 —— 槽位布局本身就有方向感(pbUp 在上面), 现场看到的方向不变
    for (int i = 0; i < kSlotCount; i++)
    {
        if (!lstHasOverride[i])
        {
            continue;
        }

        Binding &sBinding = m_lstBindings[i];
        const Override &sOverride = lstOverrides[i];

        sBinding.eMotion = sOverride.eMotion;
        sBinding.qstrMotion = MotionKey(sOverride.eMotion);
        sBinding.qstrName = sOverride.qstrName.isEmpty() ? DefaultName(sOverride.eMotion)
                                                        : sOverride.qstrName;

        if (!sOverride.qstrIcon.isEmpty())
        {
            sBinding.qstrIcon = sOverride.qstrIcon;
        }
    }

    m_bFromFile = true;

    // 校验: 一个动作只能被一个界面槽位占用(两个键抢同一个动作, 参数/回帧都会串)
    for (int i = 0; i < kSlotCount; i++)
    {
        for (int j = i + 1; j < kSlotCount; j++)
        {
            if (m_lstBindings[i].eMotion == m_lstBindings[j].eMotion)
            {
                qWarning() << "[MotionKeyMap] 动作被两个按钮同时占用, 只有第一个生效:"
                           << m_lstBindings[i].qstrMotion
                           << m_lstBindings[i].qstrButton << "&" << m_lstBindings[j].qstrButton;
            }
        }
    }

    qInfo() << "[MotionKeyMap] 已载入按钮映射:" << m_qstrSourcePath
            << "(" << kSlotCount << "个槽位)";
}

const MotionKeyMap::Binding *MotionKeyMap::FindByButton(const QString &qstrButton) const
{
    for (const Binding &sBinding : m_lstBindings)
    {
        if (sBinding.qstrButton == qstrButton)
        {
            return &sBinding;
        }
    }

    return nullptr;
}

QString MotionKeyMap::DisplayName(const GeneralMotion::MotionParams::MotionIndex eMotion,
                                  const QString &qstrFallback) const
{
    for (const Binding &sBinding : m_lstBindings)
    {
        if (sBinding.eMotion == eMotion)
        {
            return sBinding.qstrName;
        }
    }

    // 没被任何槽位占用(配置漏了一个动作)时退回出厂叫法, 再不行用调用方给的兜底文本
    const QString qstrDefault = DefaultName(eMotion);

    return qstrDefault.isEmpty() ? qstrFallback : qstrDefault;
}

QString MotionKeyMap::MotionKey(const GeneralMotion::MotionParams::MotionIndex eMotion) const
{
    const MotionDef *pDef = FindMotionDef(eMotion);

    return (pDef == nullptr) ? QString() : QString::fromLatin1(pDef->pKey);
}

QString MotionKeyMap::DefaultName(const GeneralMotion::MotionParams::MotionIndex eMotion)
{
    const MotionDef *pDef = FindMotionDef(eMotion);

    return (pDef == nullptr) ? QString() : QString::fromUtf8(pDef->pName);
}

bool MotionKeyMap::MotionFromKey(const QString &qstrKey,
                                 GeneralMotion::MotionParams::MotionIndex *pMotion)
{
    return ResolveMotionToken(qstrKey, pMotion);
}
