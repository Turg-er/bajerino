// SPDX-FileCopyrightText: 2018 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "providers/twitch/TwitchCommon.hpp"
#include "widgets/BaseWindow.hpp"

#include <pajlada/signals/signal.hpp>
#include <QComboBox>
#include <QFocusEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QRadioButton>

#include <optional>

namespace chatterino::detail {

/// a radio button that checks itself when it receives focus
class AutoCheckedRadioButton : public QRadioButton
{
public:
    AutoCheckedRadioButton(const QString &label)
        : QRadioButton(label)
    {
    }

protected:
    void focusInEvent(QFocusEvent * /*event*/) override
    {
        this->setChecked(true);
    }
};

}  // namespace chatterino::detail

namespace chatterino {

class EditableModelView;
class IndirectChannel;
class ActivityPage;
class Channel;
class SizedNotebook;
using ChannelPtr = std::shared_ptr<Channel>;

class SelectChannelDialog final : public BaseWindow
{
public:
    SelectChannelDialog(QWidget *parent = nullptr);

    void setSelectedChannel(std::optional<IndirectChannel> channel_);
    IndirectChannel getSelectedChannel() const;
    void suggestActivitySource(const ChannelPtr &channel);
    void setAutoModChannelFilter(QString channel);
    QString getAutoModChannelFilter() const;
    bool hasSeletedChannel() const;

    void setModeOverrideUi(std::optional<TwitchChannelMode> modeOverride) const;

    pajlada::Signals::NoArgSignal closed;

protected:
    void closeEvent(QCloseEvent *event) override;
    void themeChangedEvent() override;
    void scaleChangedEvent(float newScale) override;

private:
    class EventFilter : public QObject
    {
    public:
        SelectChannelDialog *dialog;

    protected:
        bool eventFilter(QObject *watched, QEvent *event) override;
    };

    struct {
        detail::AutoCheckedRadioButton *channel;
        QLabel *channelLabel;
        QLineEdit *channelName;
        QLabel *channelModeLabel;
        QComboBox *channelMode;

        detail::AutoCheckedRadioButton *whispers;
        QLabel *whispersLabel;

        detail::AutoCheckedRadioButton *mentions;
        QLabel *mentionsLabel;

        detail::AutoCheckedRadioButton *watching;
        QLabel *watchingLabel;

        detail::AutoCheckedRadioButton *live;
        QLabel *liveLabel;

        ActivityPage *activityPage;

        detail::AutoCheckedRadioButton *automod;
        QLabel *automodLabel;
        QLineEdit *automodChannel;

        QLineEdit *kickName;
        QLineEdit *youtubeSource;
        QLineEdit *tiktokSource;
        QLabel *tiktokError;

        QListWidget *multiView;
        QComboBox *multiIndicatorMode;

        SizedNotebook *notebook;
        QWidget *twitchPage;
        QWidget *kickPage;
        QWidget *youtubePage;
        QWidget *tiktokPage;
        QWidget *multiPage;
    } ui_{};

    EventFilter tabFilter_;

    std::optional<TwitchChannelMode> selectedModeOverride() const;

    ChannelPtr selectedChannel_;
    bool hasSelectedChannel_ = false;
    bool shouldApplyModeOverride_ = false;

    void ok();
    friend class EventFilter;

    void addShortcuts() override;
};

}  // namespace chatterino
