// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>
#include <QWidget>
#include "common/nextendo.h"
#include "common/uuid.h"

namespace Ui {
class ConfigureNetwork;
}

class ConfigureNetwork : public QWidget {
    Q_OBJECT

public:
    explicit ConfigureNetwork(const Core::System& system_, QWidget* parent = nullptr,
                              bool per_game = false);
    ~ConfigureNetwork() override;

    void ApplyConfiguration();

    // Why nextendo.network refuses online play, from GET /api/online-status's reason.
    static QString OnlineRefusal(const std::string& reason);

    enum class NextendoTone { Info, Success, Warning, Error };
    // The profile the Nextendo status, sign-in and sign-out apply to.
    Common::UUID NextendoProfile() const;
    QString NextendoStatus() const;
    // The network adapter row's description, which says when a saved adapter is unavailable.
    QString NetworkInterfaceNote() const;
    NextendoTone NextendoStatusTone() const {
        return nextendo_tone;
    }
    bool NextendoSigningIn() const {
        return nextendo_signing_in;
    }
    bool NextendoFriendsAvailable() const;
    // The outcome of the last friends request, empty when it needs no message.
    QString NextendoFriendsMessage() const;
    void RefreshNextendoFriends();
    void AddNextendoFriend(const QString& code);
    // Asks before a removal, over the ask widget.
    void AnswerNextendoFriend(u64 pid, Common::Nextendo::FriendAction action, QWidget* ask);

signals:
    // The status, the sign-in state or the cached friends changed.
    void NextendoChanged();

private:
    void changeEvent(QEvent*) override;
    // The Profiles page may have added or deleted users since the picker was filled.
    void showEvent(QShowEvent*) override;
    void RetranslateUI();
    void SetConfiguration();
    // Lists Automatic and every adapter with an IPv4 address, each with its address.
    void ShowNetworkInterfaces(const std::string& saved);
    // Fills the picker with the users there are now, keeping the shown one while it exists.
    void ShowNextendoProfiles();
    void SwitchNextendoProfile();
    void SignInToNextendo();
    void RenewNextendoToken();
    void UpdateNextendoStatus(const QString& error = {}, bool signed_in = false);
    void ShowNextendoFriends();
    void UpdateNextendoFriendButtons();
    // Runs a friends request for the shown profile in the background, then shows the friend list
    // it leaves cached.
    void RunFriendsRequest(std::function<Common::Nextendo::SocialResult(
                               const std::string& client_id, const Common::UUID& profile)>
                               request,
                           const QString& done = {});
    void AnswerSelectedFriend(Common::Nextendo::FriendAction action);
    void SetNextendoStatus(const QString& text, NextendoTone tone);

    std::unique_ptr<Ui::ConfigureNetwork> ui;
    std::stop_source nextendo_stop;
    bool nextendo_signing_in{};
    NextendoTone nextendo_tone{NextendoTone::Info};
    bool network_interface_chosen{};
    // The saved adapter while it is unavailable and Automatic stands in for it.
    QString network_interface_missing;
    std::optional<Common::Nextendo::OnlineStatus> nextendo_online;
    struct NextendoProfileEntry {
        Common::UUID uuid;
        QString name;
    };
    // The picker's profiles, in its order.
    std::vector<NextendoProfileEntry> nextendo_profiles;

    const Core::System& system;
    // The accounts belong to profiles, not games, so a game's properties don't offer them.
    const bool per_game;
};
