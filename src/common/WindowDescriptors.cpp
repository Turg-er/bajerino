// SPDX-FileCopyrightText: 2020 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "common/WindowDescriptors.hpp"

#include "Application.hpp"
#include "common/QLogging.hpp"
#include "debug/AssertInGuiThread.hpp"
#include "providers/kick/KickChatServer.hpp"
#include "providers/tiktok/TikTokChatServer.hpp"
#include "providers/twitch/ActivityChannel.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "providers/twitch/TwitchIrcServer.hpp"
#include "providers/youtube/YouTubeChatServer.hpp"
#include "util/MultiChannel.hpp"
#include "util/QMagicEnumTagged.hpp"
#include "widgets/Window.hpp"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QSet>

#include <algorithm>
#include <limits>
#include <span>

using namespace Qt::Literals;

namespace chatterino {

namespace {

ExpectedStr<QJsonArray> loadWindowArray(const QString &settingsPath)
{
    QFile file(settingsPath);
    if (!file.exists())
    {
        return QJsonArray{};
    }

    if (!file.open(QIODevice::ReadOnly))
    {
        return makeUnexpected(u"Failed to open file: " % file.errorString());
    }

    constexpr qint64 MAX_LAYOUT_BYTES = 8 * 1024 * 1024;
    if (file.size() > MAX_LAYOUT_BYTES)
    {
        return makeUnexpected(u"Window layout is too large"_s);
    }
    const auto data = file.read(MAX_LAYOUT_BYTES + 1);
    if (data.size() > MAX_LAYOUT_BYTES)
    {
        return makeUnexpected(u"Window layout is too large"_s);
    }
    QJsonParseError error;
    QJsonDocument document = QJsonDocument::fromJson(data, &error);
    if (error.error != QJsonParseError::NoError)
    {
        return makeUnexpected(
            u"Malformed JSON at offset %1: %2"_s.arg(error.offset)
                .arg(error.errorString()));
    }

    if (!document.isObject())
    {
        return makeUnexpected(u"Window layout root is not a JSON object"_s);
    }

    const auto windowsValue = document.object().value("windows");
    if (!windowsValue.isArray())
    {
        return makeUnexpected(u"Window layout is missing the windows array"_s);
    }

    auto windows = windowsValue.toArray();
    if (windows.isEmpty())
    {
        return makeUnexpected(u"Window layout does not contain any windows"_s);
    }

    for (const auto &windowValue : windows)
    {
        if (!windowValue.isObject())
        {
            return makeUnexpected(
                QStringLiteral("Window layout contains an invalid window"));
        }

        const auto tabsValue = windowValue.toObject().value("tabs");
        if (!tabsValue.isArray())
        {
            return makeUnexpected(
                QStringLiteral("Window layout contains a window without a "
                               "valid tabs array"));
        }

        for (const auto &tabValue : tabsValue.toArray())
        {
            if (!tabValue.isObject())
            {
                return makeUnexpected(
                    QStringLiteral("Window layout contains an invalid tab"));
            }
        }
    }

    return windows;
}

QList<QUuid> loadFilters(const QJsonValue &val)
{
    QList<QUuid> filterIds;

    if (!val.isUndefined())
    {
        const auto array = val.toArray();
        filterIds.reserve(array.size());
        for (const auto id : array)
        {
            filterIds.append(QUuid::fromString(id.toString()));
        }
    }

    return filterIds;
}

QJsonArray encodeFilters(std::span<const QUuid> filters)
{
    QJsonArray arr;
    for (const auto &f : filters)
    {
        arr.append(f.toString(QUuid::WithoutBraces));
    }
    return arr;
}

std::optional<TwitchChannelMode> decodeTwitchChannelMode(const QJsonObject &obj)
{
    const auto mode = obj["twitchChannelMode"];
    if (mode.isString())
    {
        if (auto parsed = qmagicenum::enumCast<TwitchChannelMode>(
                mode.toString(), qmagicenum::CASE_INSENSITIVE))
        {
            return parsed;
        }
    }

    const auto legacyOverride = obj["anonymousOverride"];
    if (legacyOverride.isBool())
    {
        return legacyOverride.toBool() ? TwitchChannelMode::BajerinoAnonymous
                                       : TwitchChannelMode::Authenticated;
    }

    return std::nullopt;
}

}  // namespace

ChildChannelDescriptor ChildChannelDescriptor::fromJson(const QJsonObject &obj)
{
    ChildChannelDescriptor descriptor{
        .platform = obj["platform"].toString(),
        .channelName = obj["channel"].toString(),
    };

    descriptor.twitchChannelMode = decodeTwitchChannelMode(obj);

    return descriptor;
}

QJsonObject ChildChannelDescriptor::toJson() const
{
    QJsonObject obj{
        {QLatin1StringView("platform"), this->platform},
        {QLatin1StringView("channel"), this->channelName},
    };

    if (this->twitchChannelMode.has_value())
    {
        obj.insert("twitchChannelMode",
                   qmagicenum::enumNameString(*this->twitchChannelMode));
    }

    return obj;
}

SplitDescriptor SplitDescriptor::loadFromJSON(const QJsonObject &root)
{
    const QJsonObject data = root["data"].toObject();

    SplitDescriptor descriptor;
    descriptor.type_ = data.value("type").toString();
    descriptor.activity = data["activity"].toObject();
    descriptor.server_ = data.value("server").toInt(-1);
    descriptor.twitchChannelMode_ = decodeTwitchChannelMode(data);
    descriptor.moderationMode_ = root.value("moderationMode").toBool();
    descriptor.autoModChannelFilter_ =
        data.value("autoModChannel").toString().trimmed().toLower();
    if (data.contains("channel"))
    {
        descriptor.channelName_ = data.value("channel").toString();
    }
    else
    {
        descriptor.channelName_ = data.value("name").toString();
    }
    descriptor.filters_ = loadFilters(root.value("filters"));

    auto spellOverride = root["checkSpelling"];
    if (spellOverride.isBool())
    {
        descriptor.spellCheckOverride = spellOverride.toBool();
    }

    if (descriptor.type_ == u"kick")
    {
        descriptor.kickChannelID = static_cast<uint64_t>(
            std::max<qint64>(0, data["channelID"].toInteger()));
        descriptor.kickUserID = static_cast<uint64_t>(
            std::max<qint64>(0, data["userID"].toInteger()));
        descriptor.kickRoomID = static_cast<uint64_t>(
            std::max<qint64>(0, data["roomID"].toInteger()));
    }
    else if (descriptor.type_ == u"multi")
    {
        const auto children = data["children"].toArray();
        for (const auto child : children)
        {
            descriptor.children.emplace_back(
                ChildChannelDescriptor::fromJson(child.toObject()));
        }
        auto modeStr = data["indicatorMode"].toString();
        descriptor.mcIndicator =
            qmagicenum::enumCast<MultiChannelIndicatorMode>(modeStr).value_or(
                MultiChannelIndicatorMode::PlatformBadgeIfUnselected);
        const auto activeIndex = data["activeIndex"].toInteger(-1);
        if (activeIndex >= 0 &&
            activeIndex <= std::numeric_limits<uint32_t>::max())
        {
            descriptor.mcIndex = static_cast<uint32_t>(activeIndex);
        }
    }

    return descriptor;
}

QJsonObject SplitDescriptor::toJson() const
{
    QJsonObject obj;

    obj.insert("type", "split");
    obj.insert("moderationMode", this->moderationMode_);

    QJsonObject data{{"type"_L1, this->type_}};
    if (!this->channelName_.isEmpty())
    {
        data.insert("name"_L1, this->channelName_);
    }
    if (!this->autoModChannelFilter_.isEmpty())
    {
        data.insert("autoModChannel", this->autoModChannelFilter_);
    }
    if (this->twitchChannelMode_.has_value())
    {
        data.insert("twitchChannelMode",
                    qmagicenum::enumNameString(*this->twitchChannelMode_));
    }
    if (this->type_ == u"kick")
    {
        data.insert("roomID", static_cast<qint64>(this->kickRoomID));
        data.insert("userID", static_cast<qint64>(this->kickUserID));
        data.insert("channelID", static_cast<qint64>(this->kickChannelID));
    }
    else if (this->type_ == u"multi")
    {
        QJsonArray children;
        for (const auto &child : this->children)
        {
            children.append(child.toJson());
        }
        data.insert("children", children);
        data.insert("indicatorMode",
                    qmagicenum::enumNameString(this->mcIndicator));
        data.insert("activeIndex", static_cast<qint64>(this->mcIndex));
    }
    if (!this->activity.isEmpty())
    {
        data.insert("activity", this->activity);
    }
    obj.insert("data", data);

    obj.insert("filters", encodeFilters(this->filters_));

    if (this->spellCheckOverride.has_value())
    {
        obj["checkSpelling"] = *this->spellCheckOverride;
    }

    return obj;
}

IndirectChannel SplitDescriptor::decodeChannel() const
{
    assertInGuiThread();

    auto type =
        qmagicenum::SerializedName::enumCast<Channel::Type>(this->type_);
    if (!type)
    {
        return Channel::getEmpty();
    }

    switch (*type)
    {
        case Channel::Type::Twitch:
            if (this->twitchChannelMode_)
            {
                return getApp()->getTwitch()->getOrAddChannel(
                    this->channelName_, this->twitchChannelMode_);
            }
            return getApp()->getTwitch()->getOrAddChannel(this->channelName_);
        case Channel::Type::TwitchMentions:
            return getApp()->getTwitch()->getMentionsChannel();
        case Channel::Type::TwitchWatching:
            return getApp()->getTwitch()->getWatchingChannel();
        case Channel::Type::TwitchWhispers:
            return getApp()->getTwitch()->getWhispersChannel();
        case Channel::Type::TwitchLive:
            return getApp()->getTwitch()->getLiveChannel();
        case Channel::Type::TwitchAutomod:
            return getApp()->getTwitch()->getAutomodChannel();
        case Channel::Type::TwitchActivity:
            if (auto feed = std::dynamic_pointer_cast<activityfeed::Feed>(
                    this->copySource.lock()))
            {
                return IndirectChannel(feed->duplicate());
            }
            return IndirectChannel(activityfeed::Feed::restore(this->activity));
        case Channel::Type::Misc:
            return getApp()->getTwitch()->getChannelOrEmpty(this->channelName_);
        case Channel::Type::Kick:
            return getApp()->getKickChatServer()->getOrCreate(
                this->channelName_, KickChannel::UserInit{
                                        .roomID = this->kickRoomID,
                                        .userID = this->kickUserID,
                                        .channelID = this->kickChannelID,
                                    });
        case Channel::Type::YouTube:
            return getApp()->getYouTubeChatServer()->getOrCreate(
                this->channelName_);
        case Channel::Type::TikTok:
            return getApp()->getTikTokChatServer()->getOrCreate(
                this->channelName_);
        case Channel::Type::Multi: {
            QVarLengthArray<MultiChannel::Spec, 4> specs;
            QVarLengthArray<std::optional<TwitchChannelMode>, 4> modeOverrides;
            for (const auto &child : this->children)
            {
                auto spec = MultiChannel::Spec::fromDescriptor(child);
                if (spec)
                {
                    specs.emplace_back(*std::move(spec));
                    modeOverrides.emplace_back(child.twitchChannelMode);
                }
            }
            auto original = std::dynamic_pointer_cast<MultiChannel>(
                this->copySource.lock());
            auto ptr = std::make_shared<MultiChannel>(specs, this->mcIndicator,
                                                      original.get());
            const auto channels = ptr->channels();
            for (size_t i = 0; i < channels.size(); ++i)
            {
                if (!modeOverrides[i].has_value())
                {
                    continue;
                }

                if (auto *twitchChannel = dynamic_cast<TwitchChannel *>(
                        channels[i].channel.get()))
                {
                    twitchChannel->setModeOverride(modeOverrides[i]);
                }
            }
            if (!specs.empty())
            {
                ptr->setActiveChannelIndex(
                    std::min<size_t>(this->mcIndex, specs.size() - 1));
            }
            return {std::move(ptr)};
        }
        case Channel::Type::None:
        case Channel::Type::Direct:
        case Channel::Type::TwitchEnd:
            break;  // FIXME: Remove these (#5703)
    }

    return Channel::getEmpty();
}

void SplitDescriptor::setChannel(const IndirectChannel &chan)
{
    this->type_ = qmagicenum::SerializedName::enumNameString(chan.getType());
    switch (chan.getType())
    {
        case Channel::Type::Twitch: {
            this->channelName_ = chan.get()->getName();
            if (auto *tc = dynamic_cast<TwitchChannel *>(chan.get().get()))
            {
                this->twitchChannelMode_ = tc->modeOverride();
            }
        }
        break;

        case Channel::Type::YouTube:
        case Channel::Type::TikTok:
        case Channel::Type::Misc:
            this->channelName_ = chan.get()->getName();
            break;

        case Channel::Type::Kick: {
            this->channelName_ = chan.get()->getName();
            auto *kc = dynamic_cast<KickChannel *>(chan.get().get());
            if (kc)
            {
                this->kickChannelID = kc->channelID();
                this->kickRoomID = kc->roomID();
                this->kickUserID = kc->userID();
            }
        }
        break;

        case Channel::Type::Multi: {
            this->channelName_ = chan.get()->getName();
            auto *mc = dynamic_cast<MultiChannel *>(chan.get().get());
            if (mc)
            {
                for (const auto &child : mc->channels())
                {
                    this->children.emplace_back(child.descriptor());
                }
                this->mcIndicator = mc->indicatorMode();
                this->mcIndex = mc->activeChannelIndex();
            }
        }
        break;

        case Channel::Type::TwitchWhispers:
        case Channel::Type::TwitchWatching:
        case Channel::Type::TwitchMentions:
        case Channel::Type::TwitchLive:
        case Channel::Type::TwitchAutomod:
            break;

        case Channel::Type::TwitchActivity: {
            if (auto feed =
                    std::dynamic_pointer_cast<activityfeed::Feed>(chan.get()))
            {
                this->activity = feed->config().toJson();
            }
        }
        break;

        // FIXME: Remove these (#5703)
        case Channel::Type::None:
        case Channel::Type::Direct:
        case Channel::Type::TwitchEnd:
            break;
    }
}

SplitNodeDescriptor::SplitNodeDescriptor(SplitDescriptor descriptor)
    : SplitDescriptor(std::move(descriptor))
{
}

SplitNodeDescriptor SplitNodeDescriptor::loadFromJSON(const QJsonObject &root)
{
    SplitNodeDescriptor descriptor(SplitDescriptor::loadFromJSON(root));
    descriptor.flexH_ = root["flexh"].toDouble(1.0);
    descriptor.flexV_ = root["flexv"].toDouble(1.0);
    return descriptor;
}

QJsonObject SplitNodeDescriptor::toJson() const
{
    QJsonObject obj = SplitDescriptor::toJson();
    obj.insert("flexh", this->flexH_);
    obj.insert("flexv", this->flexV_);
    return obj;
}

ContainerNodeDescriptor ContainerNodeDescriptor::loadFromJSON(
    const QJsonObject &root, unsigned depth)
{
    ContainerNodeDescriptor descriptor;
    if (depth >= 64)
    {
        return descriptor;
    }

    descriptor.flexH_ = root.value("flexh").toDouble(1.0);
    descriptor.flexV_ = root.value("flexv").toDouble(1.0);

    descriptor.vertical_ = root.value("type").toString() == "vertical";

    const auto items = root.value("items").toArray();
    for (const auto val : items)
    {
        const auto obj = val.toObject();
        auto type = obj.value("type");
        if (type.toString() == "split")
        {
            descriptor.items_.emplace_back(
                SplitNodeDescriptor::loadFromJSON(obj));
        }
        else if (type == "horizontal" || type == "vertical")
        {
            descriptor.items_.emplace_back(
                ContainerNodeDescriptor::loadFromJSON(obj, depth + 1));
        }
    }

    return descriptor;
}

QJsonObject ContainerNodeDescriptor::toJson() const
{
    QJsonObject obj;
    obj.insert("type", this->vertical_ ? "vertical" : "horizontal");
    obj.insert("flexh", this->flexH_);
    obj.insert("flexv", this->flexV_);

    QJsonArray itemsArr;
    for (const auto &n : this->items_)
    {
        itemsArr.append(std::visit(
            [](auto &&it) {
                return it.toJson();
            },
            n));
    }
    obj.insert("items", itemsArr);
    return obj;
}

TabDescriptor TabDescriptor::loadFromJSON(const QJsonObject &tabObj)
{
    TabDescriptor tab;
    // Load tab custom title
    QJsonValue titleVal = tabObj.value("title");
    if (titleVal.isString())
    {
        tab.customTitle_ = titleVal.toString();
    }

    QJsonValue colorVal = tabObj.value("tabColor");
    if (colorVal.isString())
    {
        tab.customTabColor_ = colorVal.toString();
    }

    QJsonValue groupVal = tabObj.value("groupId");
    if (groupVal.isString())
    {
        tab.groupId_ = groupVal.toString().left(64);
    }
    tab.ungroupedIndex_ =
        std::clamp(tabObj.value("ungroupedIndex").toInt(-1), -1, 100000);

    // Load tab selected state
    tab.selected_ = tabObj.value("selected").toBool(false);

    // Load tab "highlightsEnabled" state
    tab.highlightsEnabled_ = tabObj.value("highlightsEnabled").toBool(true);

    // "alwaysVisible" was used by Bajerino before Chatterino added "alwaysShow"
    tab.alwaysShow_ = tabObj.value("alwaysShow")
                          .toBool(tabObj.value("alwaysVisible").toBool(false));

    QJsonObject splitRoot = tabObj.value("splits2").toObject();

    // Load tab splits
    if (!splitRoot.isEmpty())
    {
        // root type
        auto nodeType = splitRoot.value("type").toString();
        if (nodeType == "split")
        {
            tab.rootNode_ = SplitNodeDescriptor::loadFromJSON(splitRoot);
        }
        else if (nodeType == "horizontal" || nodeType == "vertical")
        {
            tab.rootNode_ = ContainerNodeDescriptor::loadFromJSON(splitRoot);
        }
    }

    return tab;
}

ExpectedStr<WindowLayout> WindowLayout::loadFromFile(const QString &path)
{
    WindowLayout layout;
    bool hasSetAMainWindow = false;

    auto rootArray = loadWindowArray(path);
    if (!rootArray)
    {
        return makeUnexpected(std::move(rootArray).error());
    }

    for (const auto windowVal : std::as_const(*rootArray))
    {
        const QJsonObject windowObj = windowVal.toObject();

        WindowDescriptor window;

        // Load window type
        QString typeVal = windowObj.value("type").toString();
        auto type = typeVal == "main" ? WindowType::Main : WindowType::Popup;

        if (type == WindowType::Main)
        {
            if (hasSetAMainWindow)
            {
                qCDebug(chatterinoCommon)
                    << "Window Layout file contains more than one Main window "
                       "- demoting to Popup type";
                type = WindowType::Popup;
            }
            hasSetAMainWindow = true;
        }

        window.type_ = type;

        // Load window state
        if (windowObj.value("state") == "minimized")
        {
            window.state_ = WindowDescriptor::State::Minimized;
        }
        else if (windowObj.value("state") == "maximized")
        {
            window.state_ = WindowDescriptor::State::Maximized;
        }

        // Load window geometry
        {
            int x = windowObj.value("x").toInt(-1);
            int y = windowObj.value("y").toInt(-1);
            int width = windowObj.value("width").toInt(-1);
            int height = windowObj.value("height").toInt(-1);

            window.geometry_ = QRect(x, y, width, height);
        }

        // Load popup ID
        auto idVal = windowObj["popupID"];
        if (idVal.isDouble())
        {
            window.popupID = idVal.toInt(1);
        }

        bool hasSetASelectedTab = false;

        QSet<QString> groupIds;
        const QJsonArray groups = windowObj.value("tabGroups").toArray();
        constexpr auto MAX_GROUPS = 128;
        for (const auto &groupVal : groups)
        {
            if (window.tabGroups_.size() >= MAX_GROUPS)
            {
                break;
            }

            const auto groupObj = groupVal.toObject();
            const auto id = groupObj.value("id").toString().left(64);
            if (id.isEmpty() || groupIds.contains(id))
            {
                continue;
            }
            groupIds.insert(id);

            const auto storedColor =
                groupObj.value("color").toString().left(32);
            auto colorMode = groupObj.value("colorMode").toString().toLower();
            if (colorMode != "theme" && colorMode != "none" &&
                colorMode != "custom")
            {
                colorMode = storedColor.isEmpty() ? QStringLiteral("theme")
                                                  : QStringLiteral("custom");
            }

            auto icon = groupObj.value("icon").toString().toLower();
            static const QSet<QString> validIcons = {
                QStringLiteral("folder"), QStringLiteral("star"),
                QStringLiteral("heart"),  QStringLiteral("bell"),
                QStringLiteral("shield"), QStringLiteral("none"),
                QStringLiteral("custom"),
            };
            if (!validIcons.contains(icon))
            {
                icon = QStringLiteral("folder");
            }
            auto customIconPath =
                groupObj.value("customIconPath").toString().left(1024);
            if (icon != "custom")
            {
                customIconPath.clear();
            }

            window.tabGroups_.push_back({
                .id_ = id,
                .name_ = groupObj.value("name").toString().left(64),
                .colorMode_ = colorMode,
                .color_ = storedColor,
                .icon_ = icon,
                .customIconPath_ = customIconPath,
                .collapsed_ = groupObj.value("collapsed").toBool(false),
                .muted_ = groupObj.value("muted").toBool(false),
                .openMenuOnClick_ =
                    groupObj.value("openMenuOnClick").toBool(false),
            });
        }

        // Load window tabs
        QJsonArray tabs = windowObj.value("tabs").toArray();
        for (QJsonValue tabVal : tabs)
        {
            TabDescriptor tab = TabDescriptor::loadFromJSON(tabVal.toObject());
            if (tab.selected_)
            {
                if (hasSetASelectedTab)
                {
                    qCDebug(chatterinoCommon)
                        << "Window contains more than one selected tab - "
                           "demoting to unselected";
                    tab.selected_ = false;
                }
                hasSetASelectedTab = true;
            }
            window.tabs_.emplace_back(std::move(tab));
        }

        // Load emote popup position
        {
            auto emotePopup = windowObj["emotePopup"].toObject();
            layout.emotePopupBounds_ = QRect{
                emotePopup["x"].toInt(),
                emotePopup["y"].toInt(),
                emotePopup["width"].toInt(),
                emotePopup["height"].toInt(),
            };
        }

        layout.windows_.emplace_back(std::move(window));
    }

    return layout;
}

void WindowLayout::activateOrAddChannel(ProviderId provider,
                                        const QString &name)
{
    if (provider != ProviderId::Twitch || name.startsWith(u'/') ||
        name.startsWith(u'$'))
    {
        qCWarning(chatterinoWindowmanager)
            << "Only twitch channels can be set as active";
        return;
    }

    auto mainWindow = std::find_if(this->windows_.begin(), this->windows_.end(),
                                   [](const auto &win) {
                                       return win.type_ == WindowType::Main;
                                   });

    if (mainWindow == this->windows_.end())
    {
        this->windows_.emplace_back(WindowDescriptor{
            .type_ = WindowType::Main,
            .geometry_ = {-1, -1, -1, -1},
            .tabs_ =
                {
                    TabDescriptor{
                        .selected_ = true,
                        .rootNode_ = SplitNodeDescriptor{{
                            .type_ = "twitch",
                            .channelName_ = name,
                        }},
                    },
                },
        });
        return;
    }

    TabDescriptor *bestTab = nullptr;
    // The tab score is calculated as follows:
    // +2 for every split
    // +1 if the desired split has filters
    // Thus lower is better and having one split of a channel is preferred over multiple
    size_t bestTabScore = std::numeric_limits<size_t>::max();

    for (auto &tab : mainWindow->tabs_)
    {
        tab.selected_ = false;

        if (!tab.rootNode_)
        {
            continue;
        }

        // recursive visitor
        struct Visitor {
            const QString &spec;
            size_t score = 0;
            bool hasChannel = false;

            void operator()(const SplitNodeDescriptor &split)
            {
                this->score += 2;
                if (split.channelName_ == this->spec)
                {
                    this->hasChannel = true;
                    if (!split.filters_.empty())
                    {
                        this->score += 1;
                    }
                }
            }

            void operator()(const ContainerNodeDescriptor &container)
            {
                for (const auto &item : container.items_)
                {
                    std::visit(*this, item);
                }
            }
        } visitor{name};

        std::visit(visitor, *tab.rootNode_);

        if (visitor.hasChannel && visitor.score < bestTabScore)
        {
            bestTab = &tab;
            bestTabScore = visitor.score;
        }
    }

    if (bestTab)
    {
        bestTab->selected_ = true;
        return;
    }

    TabDescriptor tab{
        .selected_ = true,
        .rootNode_ = SplitNodeDescriptor{{
            .type_ = "twitch",
            .channelName_ = name,
        }},
    };
    mainWindow->tabs_.emplace_back(tab);
}

}  // namespace chatterino
