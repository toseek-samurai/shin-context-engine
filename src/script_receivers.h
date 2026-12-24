#pragma once

#include "structure_syntax_detail.h"

#include <map>
#include <set>

namespace shin::context::structure {

// All nodes and spellings borrow a single parse. No inferred receiver
// survives extraction or grants access to an unobserved dependency.
struct ScriptReceiver {
    TSNode name{};
    bool is_static = false;
    bool type_only = false;
    enum class Origin { ordinary, base, factory, replacement } origin = Origin::ordinary;
    TSNode replacement{};
};

class ScriptReceivers {
public:
    explicit ScriptReceivers(std::string_view text) : source_(text) {}
    void observe(TSNode node, std::string_view type, bool collect, const TSNode& owner, const TSNode& outer);
    void bind_writes();
    ScriptReceiver resolve(TSNode callee);
    struct ClassWrite { TSNode owner; std::string_view member; bool is_static, own; };
    const std::vector<ClassWrite>& class_writes() const { return class_writes_; }
    bool replaced(std::string_view owner, std::string_view member, bool is_static) const;
    const std::vector<TSNode>& calls() const { return calls_; }

private:
    using Word = std::string_view;
    struct Scope {
        uint32_t first, last;
        bool contains(uint32_t byte) const { return first <= byte && byte < last; }
    };
    struct Variable {
        Scope scope{};
        uint32_t declared = 0;
        TSNode type{}, constructor{};
        bool parameter = false, invalid = false;
    };
    std::map<Word, std::vector<Variable>> variables_;
    std::set<Word> uncertain_;
    std::map<Word, std::vector<Scope>> hidden_types_;
    std::map<const Variable*, std::map<Word, TSNode>> overrides_;
    std::map<const Variable*, TSNode> aliases_;
    std::vector<ClassWrite> class_writes_;
    std::map<Word, std::set<Word>> instance_writes_;
    std::map<std::pair<Word, bool>, std::set<Word>> class_overrides_;
    std::vector<TSNode> writes_, calls_;
    Word source_;
    Variable unknown_{.invalid = true};

    Variable* lookup(TSNode name);
    bool hidden_type(TSNode name) const;
    void override_member(TSNode object, Word member, TSNode write = {});
    void mutation_call(TSNode callee);
    void declare(TSNode node, TSNode scope, TSNode name, bool parameter);
};

} // namespace shin::context::structure
