#include "query_operator.h"
#include <sstream>
#include <limits>

// ====================== JSON 辅助函数（弃用正则，手写parser）======================

static size_t find_key(const std::string& json, size_t start, const std::string& key) {
    size_t pos = start;
    while (pos < json.size()) {
        pos = json.find('"' + key + '"', pos);
        if (pos == std::string::npos) return std::string::npos;
        size_t colon = json.find(':', pos);
        if (colon == std::string::npos) { pos++; continue; }
        return colon;
    }
    return std::string::npos;
}

static std::string json_get_string(const std::string& json, const std::string& key) {
    size_t colon = find_key(json, 0, key);
    if (colon == std::string::npos) return "";
    size_t pos = colon + 1;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) pos++;
    if (pos >= json.size() || json[pos] != '"') return "";
    pos++;
    std::string result;
    while (pos < json.size()) {
        if (json[pos] == '\\' && pos + 1 < json.size()) {
            char escaped = json[pos + 1];
            if (escaped == 'n') result += '\n';
            else if (escaped == 't') result += '\t';
            else if (escaped == 'r') result += '\r';
            else if (escaped == '"') result += '"';
            else if (escaped == '\\') result += '\\';
            else result += json[pos + 1];
            pos += 2;
        } else if (json[pos] == '"') {
            break;
        } else {
            result += json[pos++];
        }
    }
    return result;
}

static long long json_get_int(const std::string& json, const std::string& key) {
    size_t colon = find_key(json, 0, key);
    if (colon == std::string::npos) return 0;
    size_t pos = colon + 1;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) pos++;
    long long result = 0;
    bool negative = false;
    if (pos < json.size() && json[pos] == '-') { negative = true; pos++; }
    while (pos < json.size() && json[pos] >= '0' && json[pos] <= '9') {
        result = result * 10 + (json[pos] - '0');
        pos++;
    }
    return negative ? -result : result;
}

// ====================== QueryPlan 实现 ======================

QueryPlan QueryPlan::parse(const std::string& json) {
    QueryPlan plan;
    plan.scan_prefix = json_get_string(json, "prefix");
    plan.start_time = static_cast<uint64_t>(json_get_int(json, "start_time"));
    plan.end_time = static_cast<uint64_t>(json_get_int(json, "end_time"));
    plan.aggregate.op = json_get_string(json, "op");
    plan.aggregate.field = json_get_string(json, "field");
    return plan;
}

std::string QueryPlan::serialize_partial(const PartialResult& result) const {
    std::ostringstream oss;
    oss << "{\"op\":\"" << result.op << "\","
        << "\"sum\":" << result.sum << ","
        << "\"count\":" << result.count << ","
        << "\"min\":" << result.min_val << ","
        << "\"max\":" << result.max_val << "}";
    return oss.str();
}

// ====================== ScanOperator 实现 ======================

ScanOperator::ScanOperator(StorageEngine* engine, const std::string& prefix,
                           uint64_t start, uint64_t end)
    : engine_(engine), prefix_(prefix), start_time_(start), end_time_(end) {}

void ScanOperator::open() {
    if (opened_) return;
    opened_ = true;
    // Scan with prefix range
    entries_ = engine_->scan(prefix_, prefix_ + "~");
    pos_ = 0;
}

bool ScanOperator::next() {
    if (!opened_) open();
    if (pos_ >= entries_.size()) return false;
    ++pos_;
    return true;
}

void ScanOperator::close() {
    entries_.clear();
    pos_ = 0;
    opened_ = false;
}

const KVEntry& ScanOperator::current() const {
    return entries_[pos_ - 1];
}

// ====================== FilterOperator 实现 ======================

FilterOperator::FilterOperator(Operator* input, const std::string& key_prefix)
    : input_(input), key_prefix_(key_prefix) {}

bool FilterOperator::next() {
    while (input_->next()) {
        const auto& entry = input_->current();
        // Check if key starts with the prefix filter
        if (entry.key.compare(0, key_prefix_.size(), key_prefix_) == 0) {
            return true;
        }
    }
    return false;
}

// ====================== AggregateOperator 实现 ======================

AggregateOperator::AggregateOperator(Operator* input, const std::string& op)
    : input_(input), op_(op) {}

void AggregateOperator::open() {
    if (done_) return;
    done_ = true;
    result_.op = op_;

    // Initialize min/max for MIN/MAX operations
    if (op_ == "MIN") {
        result_.min_val = std::numeric_limits<double>::max();
    } else if (op_ == "MAX") {
        result_.max_val = std::numeric_limits<double>::lowest();
    }

    input_->open();
    while (input_->next()) {
        const auto& entry = input_->current();
        if (entry.deleted) continue;

        try {
            double val = std::stod(entry.value);
            update(val);
        } catch (...) {
            // Skip non-numeric values
            continue;
        }
    }
}

void AggregateOperator::update(double val) {
    result_.has_value = true;
    result_.sum += val;
    result_.count += 1;

    if (op_ == "MIN") {
        result_.min_val = std::min(result_.min_val, val);
    } else if (op_ == "MAX") {
        result_.max_val = std::max(result_.max_val, val);
    }
}

const KVEntry& AggregateOperator::current() const {
    return dummy_entry_;
}

// ====================== LimitOperator 实现 ======================

LimitOperator::LimitOperator(Operator* input, int limit)
    : input_(input), limit_(limit) {}

bool LimitOperator::next() {
    if (count_ >= limit_) return false;
    if (!input_->next()) return false;
    ++count_;
    return true;
}

// ====================== 查询执行 ======================

PartialResult execute_query_plan(StorageEngine* engine, const QueryPlan& plan) {
    // Create operator chain: Scan -> Filter -> Aggregate
    ScanOperator* scan = new ScanOperator(engine, plan.scan_prefix,
                                          plan.start_time, plan.end_time);

    // If aggregate op is COUNT, we don't need Filter, just Scan -> Aggregate
    // Otherwise: Scan -> Filter -> Aggregate
    Operator* last = scan;

    FilterOperator* filter = nullptr;
    if (!plan.aggregate.op.empty() && plan.aggregate.op != "COUNT") {
        filter = new FilterOperator(scan, plan.scan_prefix);
        last = filter;
    }

    AggregateOperator* agg = new AggregateOperator(last, plan.aggregate.op);
    agg->open();

    PartialResult result = agg->partial_result();

    // Cleanup
    agg->close();
    delete agg;
    if (filter) delete filter;
    delete scan;

    return result;
}
