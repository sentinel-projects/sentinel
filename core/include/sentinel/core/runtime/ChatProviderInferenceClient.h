// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sentinel/core/interfaces/IChatProvider.h"
#include "sentinel/core/model/ModelRouting.h"
#include "sentinel/core/runtime/LocalInference.h"

#include <memory>

namespace sentinel::core {

// Runs manual (non-agent) inference through the IChatProvider of a router-resolved
// ModelBinding (SEN-RT-001), so that path uses the same provider behaviour, capability
// checks and transport as chat instead of constructing an endpoint client itself.
// Cancellation, the request timeout, the output budget and sampling settings are passed
// to the provider; the reply is mapped back to the manual-inference result types.
class ChatProviderInferenceClient final : public ILocalInferenceClient {
public:
    ChatProviderInferenceClient(std::shared_ptr<IChatProvider> provider, ModelBinding binding);
    LocalInferenceResponse infer(const LocalInferenceRequest& request) override;
    QString statusSummary() const override;

private:
    std::shared_ptr<IChatProvider> provider_;
    ModelBinding binding_;
};

class ChatProviderInferenceStreamClient final : public ILocalInferenceStreamClient {
public:
    ChatProviderInferenceStreamClient(std::shared_ptr<IChatProvider> provider,
                                      ModelBinding binding);
    LocalInferenceStreamResult
    startStream(const LocalInferenceRequest& request,
                const std::function<void(const LocalInferenceStreamChunk&)>& onChunk) override;
    QString statusSummary() const override;
    bool isAvailable() const override;

private:
    std::shared_ptr<IChatProvider> provider_;
    ModelBinding binding_;
};

} // namespace sentinel::core
