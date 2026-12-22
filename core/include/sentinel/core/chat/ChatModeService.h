// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sentinel/core/app/StorageAdmission.h"
#include "sentinel/core/chat/ChatSession.h"
#include "sentinel/core/chat/IConversationStore.h"
#include "sentinel/core/context/ContextBudgetManager.h"
#include "sentinel/core/model/ModelService.h"
#include "sentinel/core/sentinel/SentinelContract.h"

#include "sentinel/core/interfaces/IMemoryStore.h"
#include <QObject>
#include <QSet>
#include <QThread>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>

namespace sentinel::core {

enum class ChatAttachmentState { Selected, Processing, Ready, Rejected };

struct ChatAttachment {
    QString id;
    QString fileName;
    QString mimeType;
    qint64 sizeBytes = 0;
    QString localReference;
    ChatAttachmentState state = ChatAttachmentState::Selected;
    QString compatibilityReason;
    QString text;
    QByteArray imageBytes;
};

class ChatModeService final : public QObject {
    Q_OBJECT
public:
    ChatModeService(ModelService& models, ChatSession& session, IConversationStore& store,
                    QObject* parent = nullptr);
    ~ChatModeService() override;
    void setStorageAdmission(std::shared_ptr<StorageAdmission> admission) {
        admission_ = std::move(admission);
    }
    bool send(const QString& conversationId, const QString& text,
              const QList<ChatAttachment>& attachments = {}, const ModelSelection& selection = {},
              bool requireLocal = false);
    bool regenerate(const QString& conversationId, int userMessageId,
                    const ModelSelection& selection = {}, bool requireLocal = false);
    bool retry(const QString& conversationId, int assistantMessageId,
               const ModelSelection& selection = {}, bool requireLocal = false);
    bool sendExisting(const QString& conversationId, int userMessageId, int replacesMessageId = 0,
                      const ModelSelection& selection = {}, bool requireLocal = false);
    void setResponseProfileInstructions(QString instructions) { profileInstructions_ = instructions.left(2000); }
    // An instruction for the next request only (for example "this answer will be spoken").
    void setNextReplyInstruction(QString instruction) {
        nextReplyInstruction_ = instruction.left(1000);
    }
    // Who the user is and what this machine is, for the Sentinel contract; unset uses
    // SentinelContract::localDefaults(). Model and mode are filled per request.
    void setContractContext(std::function<SentinelContractInput()> provider) {
        contractContext_ = std::move(provider);
    }
    // Written chat or spoken conversation; decides the contract's mode line.
    void setInteractionMode(SentinelInteractionMode mode) {
        interactionMode_ = mode;
    }
    SentinelInteractionMode interactionMode() const {
        return interactionMode_;
    }
    // The user's sampling settings for chat requests; unset keeps the provider default.
    void setSampling(std::optional<double> temperature, std::optional<double> topP) {
        temperature_ = temperature;
        topP_ = topP;
    }
    void setScopedMemory(const IMemoryStore* store,
                         std::function<MemoryAccessContext(const QString&)> context) {
        memory_ = store;
        memoryContext_ = std::move(context);
    }
    QJsonObject budgetDiagnostics() const {
        return budgetDiagnostics_;
    }
    bool stop();
    bool tryShutdown(int timeoutMs);
    bool busy() const;
    ChatMessage activeMessage() const;
    ChatProviderErrorCategory lastError() const;

signals:
    void messagesChanged();
    void requestStateChanged();
    // Text of the active answer as it streams in (spoken conversation speaks it at once).
    void answerDelta(const QString& delta);

private:
    bool runTurn(const QString& conversationId, int userMessageId, int replacesMessageId,
                 const ModelSelection& selection = {}, bool requireLocal = false);
    void acceptDelta(const QString& conversationId, int messageId, const QString& delta);
    void acceptResult(const QString& conversationId, int messageId, const ChatProviderReply& reply);
    bool persist(const QString& conversationId, const ChatMessage& message);
    struct StructuredChatContext {
        QString systemPrompt;
        QList<ChatTurn> history;
        QString userMessage;
    };
    ContextBudgetResult contextFor(const QString& conversationId, int userMessageId,
                                   const ModelBinding& binding, const ChatRequestOptions& options,
                                   StructuredChatContext* structured = nullptr) const;
    QString contractInstruction(const ModelBinding& binding, const QString& userText) const;
    static ChatProviderErrorCategory bindingError(ModelBindingError error);

    std::shared_ptr<StorageAdmission> admission_;
    std::uint64_t requestGeneration_ = 0;
    QJsonObject budgetDiagnostics_;
    const IMemoryStore* memory_ = nullptr;
    std::function<MemoryAccessContext(const QString&)> memoryContext_;
    ModelService& models_;
    ChatSession& session_;
    IConversationStore& store_;
    bool stopping_ = false;
    QThread* worker_ = nullptr;
    QSet<QThread*> workers_;
    std::shared_ptr<std::atomic_bool> cancellation_;
    QString profileInstructions_;
    std::function<SentinelContractInput()> contractContext_;
    SentinelInteractionMode interactionMode_ = SentinelInteractionMode::TextChat;
    // Consumed by the const request assembly of the next send.
    mutable QString nextReplyInstruction_;
    std::optional<double> temperature_;
    std::optional<double> topP_;
    QString activeConversationId_;
    int activeMessageId_ = 0;
    qint64 lastPersistMs_ = 0;
    ChatProviderErrorCategory lastError_ = ChatProviderErrorCategory::None;
};

} // namespace sentinel::core
