#pragma once
#include "shin/observer/observer.h"

namespace shin::observer {
struct LocalProjectRequest;
Json source_read_selection(const LocalProjectRequest& request);

// Presentation only. Callers retain admission, publication locks and final
// source/authority verification before returning the response.
class LocalContextDelivery {
public:
    LocalContextDelivery(Json& response, const Config& config) : response_(response), config_(config) {}
    void query(Json documents, const Json& source, const Json& scope);
    bool shows_leading_source() const;
    void followup(const Json& source, const Json& selection = nullptr);
    void summarize(double measured_retrieval_ms = 0) const;
private:
    Json view_binding(const char* schema) const;
    Json& response_;
    const Config& config_;
    Json receipt_;
    std::size_t upstream_ = 0;
    bool readable_ = false;
    Json jsx_usage_, call_usage_, function_usage_, call_path_, call_ambiguity_;
};
} // namespace shin::observer
