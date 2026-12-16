#include "corvus/llm_client.h"

#include <utility>

namespace corvus {

LLMError::LLMError(Kind kind, int httpStatus, const std::string& message, std::string providerCode,
                   std::string requestId)
    : std::runtime_error(message),
      kind_(kind),
      httpStatus_(httpStatus),
      providerCode_(std::move(providerCode)),
      requestId_(std::move(requestId)) {}

LLMError::Kind LLMError::kind() const noexcept { return kind_; }

int LLMError::httpStatus() const noexcept { return httpStatus_; }

const std::string& LLMError::providerCode() const noexcept { return providerCode_; }

const std::string& LLMError::requestId() const noexcept { return requestId_; }

}  // namespace corvus
