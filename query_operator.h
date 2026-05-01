#ifndef QUERY_OPERATOR_H
#define QUERY_OPERATOR_H

#include "memtable_wal.h"
#include <string>
#include <vector>
#include <memory>

// ====================== 查询计划 ======================

struct PartialResult {
    std::string op;
    double sum{0};
    double count{0};
    double min_val{0};
    double max_val{0};
    bool has_value{false};
};

struct QueryPlan {
    std::string scan_prefix;
    uint64_t start_time{0};
    uint64_t end_time{0};

    struct Aggregate {
        std::string op;   // "COUNT", "SUM", "AVG", "MIN", "MAX"
        std::string field;
    } aggregate;

    int limit{-1};

    static QueryPlan parse(const std::string& json);
    std::string serialize_partial(const PartialResult& result) const;
};

// ====================== 算子基类 ======================

class Operator {
public:
    virtual ~Operator() = default;
    virtual void open() = 0;
    virtual bool next() = 0;
    virtual void close() = 0;
    virtual const KVEntry& current() const = 0;
};

// ====================== Scan 算子 ======================

class ScanOperator : public Operator {
public:
    ScanOperator(StorageEngine* engine, const std::string& prefix,
                 uint64_t start, uint64_t end);
    void open() override;
    bool next() override;
    void close() override;
    const KVEntry& current() const;

private:
    StorageEngine* engine_;
    std::string prefix_;
    uint64_t start_time_;
    uint64_t end_time_;
    std::vector<KVEntry> entries_;
    size_t pos_{0};
    bool opened_{false};
};

// ====================== Filter 算子 ======================

class FilterOperator : public Operator {
public:
    FilterOperator(Operator* input, const std::string& key_prefix);
    void open() override { input_->open(); }
    bool next() override;
    void close() override { input_->close(); }
    const KVEntry& current() const { return input_->current(); }

private:
    Operator* input_;
    std::string key_prefix_;
};

// ====================== Aggregate 算子 ======================

class AggregateOperator : public Operator {
public:
    AggregateOperator(Operator* input, const std::string& op);
    void open() override;
    bool next() override { return false; }
    void close() override { input_->close(); }
    const KVEntry& current() const override;
    PartialResult partial_result() const { return result_; }

private:
    void update(double val);
    Operator* input_;
    std::string op_;
    PartialResult result_;
    bool done_{false};
    KVEntry dummy_entry_;
};

// ====================== Limit 算子 ======================

class LimitOperator : public Operator {
public:
    LimitOperator(Operator* input, int limit);
    void open() override { input_->open(); }
    bool next() override;
    void close() override { input_->close(); }
    const KVEntry& current() const { return input_->current(); }

private:
    Operator* input_;
    int limit_;
    int count_{0};
};

// ====================== 查询执行 ======================

PartialResult execute_query_plan(StorageEngine* engine, const QueryPlan& plan);

#endif // QUERY_OPERATOR_H
