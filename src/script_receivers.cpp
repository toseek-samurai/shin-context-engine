#include "script_receivers.h"

namespace shin::context::structure {
namespace {

TSNode unwrap(TSNode node) {
    for (unsigned i = 0; i < 8; ++i) {
        const auto type = node_type(node);
        if (type != "parenthesized_expression" && type != "non_null_expression") break;
        if (ts_node_named_child_count(node) != 1) return {};
        node = child(node, 0);
    }
    return node;
}

TSNode constructed(TSNode value) {
    const auto expr = unwrap(value);
    return node_type(expr) == "new_expression" ? field(expr, "constructor") : TSNode{};
}

bool prototype(TSNode node, std::string_view source) {
    if (node_type(node) == "member_expression")
        return node_text(field(node, "property"), source) == "prototype";
    if (node_type(node) != "subscript_expression") return false;
    const auto key = field(node, "index");
    return node_type(key) == "string" && literal(node_text(key, source)) == "prototype";
}

ScriptReceiver factory_result(TSNode call) {
    const auto name = field(call, "function");
    if (node_type(name) != "identifier" && node_type(name) != "member_expression") return {};
    return {name, false, false, ScriptReceiver::Origin::factory};
}

// A single direct write immediately before a call is different from a
// conditional override, a deferred callback, or an arbitrary setter.
TSNode adjacent_assignment(TSNode write, TSNode callee, uint32_t declared) {
    if (node_type(write) != "assignment_expression") return {};
    const auto statement = parent(write);
    const auto call = parent(callee);
    const auto use = parent(call);
    if (node_type(statement) != "expression_statement" || node_type(call) != "call_expression" ||
        (node_type(use) != "expression_statement" && node_type(use) != "return_statement") ||
        !ts_node_eq(ts_node_prev_named_sibling(use), statement)) return {};
    const auto creation = ts_node_prev_named_sibling(statement);
    if (node_type(creation) != "lexical_declaration" || ts_node_named_child_count(creation) != 1 ||
        ts_node_end_byte(child(creation, 0)) != declared) return {};
    const auto scope = node_type(parent(statement));
    if (scope != "program" && scope != "statement_block") return {};
    const auto replacement = field(write, "right");
    return node_type(replacement) == "identifier" ? replacement : TSNode{};
}

TSNode annotation(TSNode node) {
    const auto type = field(node, "type");
    if (ts_node_is_null(type) || ts_node_named_child_count(type) != 1) return {};
    auto name = child(type, 0);
    if (node_type(name) == "generic_type") name = field(name, "name");
    return node_type(name) == "type_identifier" || node_type(name) == "nested_type_identifier" ? name : TSNode{};
}

ScriptReceiver current_class(TSNode node) {
    // Arrows capture this. A normal function or object-literal method does not.
    TSNode inner{};
    for (unsigned depth = 0; depth < kPathDepthLimit && !ts_node_is_null(node); ++depth, inner = node, node = parent(node)) {
        const auto type = node_type(node);
        if (type == "method_definition" || type == "public_field_definition") {
            // A computed key or decorator is evaluated outside the
            // initializer's receiver. Only descend from the value itself.
            if (type == "public_field_definition" && !ts_node_eq(inner, field(node, "value"))) return {};
            if (type == "method_definition" && !ts_node_eq(inner, field(node, "body")) &&
                !ts_node_eq(inner, field(node, "parameters"))) return {};
            const auto owner = parent(parent(node));
            if (!script_class(node_type(owner))) return {};
            const auto enclosing = parent(owner);
            if (node_type(enclosing) != "program" && !(node_type(enclosing) == "export_statement" &&
                node_type(parent(enclosing)) == "program")) return {};
            bool is_static = false;
            for (uint32_t i = 0; i < ts_node_child_count(node); ++i)
                is_static |= node_type(ts_node_child(node, i)) == "static";
            return {field(owner, "name"), is_static};
        }
        if (type == "function_expression" || type == "function_declaration" || type == "generator_function" ||
            type == "generator_function_declaration" || type == "class_body") break;
    }
    return {};
}

} // namespace

void ScriptReceivers::declare(TSNode node, TSNode scope, TSNode name, bool parameter) {
    if (node_type(name) != "identifier") return;
    const auto spelling = node_text(name, source_);
    if (spelling.empty() || spelling.size() > 128) return;
    auto& declarations = variables_[spelling];
    if (declarations.size() == kObservationLimit) { uncertain_.insert(spelling); return; }
    auto& var = declarations.emplace_back();
    var.scope = {ts_node_start_byte(scope), ts_node_end_byte(scope)};
    var.declared = ts_node_end_byte(node);
    var.parameter = parameter;
    var.type = annotation(node);
    const auto value = field(node, "value");
    var.constructor = constructed(value);
    if (!parameter && (node_type(value) == "identifier" || prototype(value, source_))) {
        // Store syntax only. Addresses are stable only after all declarations.
        writes_.push_back(node);
    }
    if (!parameter && ts_node_is_null(field(node, "type")) && node_type(unwrap(value)) == "call_expression")
        var.constructor = unwrap(value);
    // Reject a union, assertion, unknown value or conflicting constructor.
    // A parameter's default value alone cannot establish its type.
    var.invalid = (parameter && ts_node_is_null(var.type)) ||
        (!ts_node_is_null(field(node, "type")) && ts_node_is_null(var.type)) ||
        (!ts_node_is_null(value) && ts_node_is_null(var.constructor)) ||
        (!ts_node_is_null(var.type) && !ts_node_is_null(var.constructor) &&
            node_text(var.type, source_) != node_text(var.constructor, source_));
}

void ScriptReceivers::observe(TSNode node, std::string_view type, bool collect, const TSNode& owner, const TSNode& outer) {
    if (type == "call_expression" && collect) {
        const auto callee = field(node, "function");
        if (node_type(callee) == "member_expression") {
            calls_.push_back(callee);
            const auto object = field(callee, "object");
            if (node_type(object) == "identifier") {
                const auto name = node_text(object, source_);
                if (name == "Object" || name == "Reflect") writes_.push_back(callee);
            }
        }
    } else if (type == "variable_declarator") {
        auto scope = outer;
        if (node_type(scope) == "export_statement") scope = parent(scope);
        const auto name = field(node, "name");
        const auto kind = node_type(scope);
        if (node_type(owner) == "lexical_declaration" &&
            (kind == "program" || kind == "statement_block" || kind == "for_statement"))
            declare(node, scope, name, false);
        else if (node_type(name) == "identifier") uncertain_.insert(node_text(name, source_));
    } else if (type == "required_parameter" || type == "optional_parameter") {
        declare(node, outer, field(node, "pattern"), true);
    } else if (type == "arrow_function" && !ts_node_is_null(field(node, "parameter"))) {
        declare(node, node, field(node, "parameter"), true);
    } else if (type == "assignment_expression" || type == "augmented_assignment_expression" ||
               type == "update_expression" || type == "for_in_statement" ||
               (type == "unary_expression" && node_type(ts_node_child(node, 0)) == "delete")) {
        writes_.push_back(node);
    } else if (type == "catch_clause" || type == "shorthand_property_identifier_pattern" ||
               type == "rest_pattern" || type == "pair_pattern" || type == "array_pattern") {
        // Unmodelled declarations and destructuring writes veto the spelling.
        for (uint32_t i = 0; i < ts_node_named_child_count(node); ++i) {
            const auto part = child(node, i);
            if (node_type(part) == "identifier") uncertain_.insert(node_text(part, source_));
        }
        if (type == "shorthand_property_identifier_pattern") uncertain_.insert(node_text(node, source_));
    } else if (type == "type_parameter" || type == "type_alias_declaration" || type == "interface_declaration") {
        auto scope = owner;
        if (type == "type_parameter" || node_type(scope) == "export_statement") scope = outer;
        if (!ts_node_is_null(scope))
            hidden_types_[node_text(field(node, "name"), source_)].push_back(
                {ts_node_start_byte(scope), ts_node_end_byte(scope)});
    } else if (script_class(type) || type == "function_declaration") {
        const auto scope = owner;
        if (node_type(scope) != "program" && node_type(scope) != "export_statement")
            uncertain_.insert(node_text(field(node, "name"), source_));
    }
}

// Lexical scopes in a syntax tree are nested or disjoint. Look only at
// declarations of this spelling instead of walking parents for every call.
// The first lookup follows the last declaration, so variable addresses are
// stable while writes and calls are bound.
ScriptReceivers::Variable* ScriptReceivers::lookup(TSNode name) {
    const auto it = variables_.find(node_text(name, source_));
    if (it == variables_.end()) return nullptr;
    const auto position = ts_node_start_byte(name);
    Variable* best = nullptr;
    for (auto& var : it->second) {
        if (!var.scope.contains(position)) continue;
        if (!best || var.scope.first > best->scope.first || var.scope.last < best->scope.last)
            best = &var;
        else if (var.scope.first == best->scope.first && var.scope.last == best->scope.last)
            return &unknown_;
    }
    return best;
}

bool ScriptReceivers::hidden_type(TSNode name) const {
    const auto it = hidden_types_.find(node_text(name, source_));
    if (it == hidden_types_.end()) return false;
    const auto position = ts_node_start_byte(name);
    return it->second.size() > kObservationLimit ||
        std::any_of(it->second.begin(), it->second.end(), [position](Scope scope) { return scope.contains(position); });
}

bool ScriptReceivers::replaced(Word owner, Word member, bool is_static) const {
    const auto it = class_overrides_.find({owner, is_static});
    return it != class_overrides_.end() && (it->second.contains(member) || it->second.contains("*"));
}

void ScriptReceivers::override_member(TSNode object, Word member, TSNode write) {
    object = unwrap(object);
    if (member.empty() || member.size() > 128 || member == "__proto__") member = "*";
    // A write through an alias invalidates the original receiver. It
    // cannot establish which replacement will run through the original.
    if (node_type(object) == "identifier") {
        auto* var = lookup(object);
        if (const auto it = aliases_.find(var); it != aliases_.end()) {
            object = it->second;
            var = node_type(object) == "identifier" ? lookup(object) : nullptr;
            write = {};
        }
        if (var) {
            auto [it, fresh] = overrides_[var].emplace(member, write);
            if (!fresh) it->second = {};
            return;
        }
    }
    TSNode owner{};
    bool is_static = false;
    if (node_type(object) == "this") {
        const auto receiver = current_class(object);
        owner = receiver.name;
        is_static = receiver.is_static;
        // Binding a method to this preserves its implementation.
        if (node_type(write) == "assignment_expression") {
            const auto value = field(write, "right");
            const auto fn = field(value, "function");
            const auto self = field(fn, "object");
            const auto args = field(value, "arguments");
            if (node_type(value) == "call_expression" && node_type(fn) == "member_expression" &&
                node_text(field(fn, "property"), source_) == "bind" &&
                node_type(field(self, "object")) == "this" && node_text(field(self, "property"), source_) == member &&
                !ts_node_is_null(args) && ts_node_named_child_count(args) == 1 && node_type(child(args, 0)) == "this") return;
        }
    } else if (node_type(object) == "identifier") {
        owner = object;
        is_static = member != "prototype";
        if (!is_static) member = "*";
    } else if (prototype(object, source_)) {
        owner = field(object, "object");
        if (node_type(owner) == "identifier") {
            const auto alias = aliases_.find(lookup(owner));
            if (alias != aliases_.end()) owner = alias->second;
        }
    }
    if (ts_node_is_null(owner)) return;
    const auto name = node_text(owner, source_);
    if (name.empty() || name.size() > 128) return;
    const bool own = !is_static && node_type(object) == "this";
    auto& changes = own ? instance_writes_[name] : class_overrides_[{name, is_static}];
    if (changes.insert(member).second) class_writes_.push_back({owner, member, is_static, own});
}

void ScriptReceivers::mutation_call(TSNode callee) {
    const auto name = node_text(field(callee, "property"), source_);
    const auto args = field(parent(callee), "arguments");
    if (ts_node_is_null(args) || ts_node_named_child_count(args) < 2) return;
    const auto object = child(args, 0);
    if (name == "assign" || name == "defineProperties") {
        // Literal keys affect only their own slots. An unknown source,
        // computed key or spread can replace any member of the receiver.
        for (uint32_t i = 1; i < ts_node_named_child_count(args); ++i) {
            const auto source = child(args, i);
            if (node_type(source) != "object") return override_member(object, "*");
            for (uint32_t j = 0; j < ts_node_named_child_count(source); ++j) {
                const auto entry = child(source, j);
                const auto kind = node_type(entry);
                if (kind == "comment") continue;
                const auto key = kind == "pair" ? field(entry, "key") :
                    kind == "method_definition" ? field(entry, "name") : entry;
                const auto member = literal(node_text(key, source_));
                if (member.empty()) return override_member(object, "*");
                override_member(object, member);
            }
        }
    } else if (name == "setPrototypeOf") {
        override_member(object, "*");
    } else if (name == "defineProperty" || name == "set" || name == "deleteProperty") {
        const auto key = child(args, 1);
        override_member(object, node_type(key) == "string" ? literal(node_text(key, source_)) : Word{});
    }
}

void ScriptReceivers::bind_writes() {
    // Resolve alias writes after the walk so inner declarations always win.
    for (const auto node : writes_) {
        const bool declaration = node_type(node) == "variable_declarator";
        if (!declaration && node_type(node) != "assignment_expression") continue;
        const auto name = field(node, declaration ? "name" : "left");
        if (node_type(name) != "identifier") continue;
        auto target = field(node, declaration ? "value" : "right");
        if (node_type(target) == "identifier") {
            // Collapse chains in declaration order without walking a
            // chain for every mutation. Ignore forward references.
            if (auto* source = lookup(target)) {
                if (source->declared > ts_node_start_byte(target)) continue;
                const auto it = aliases_.find(source);
                if (it != aliases_.end()) target = it->second;
            }
        } else if (!prototype(target, source_)) continue;
        if (auto* var = lookup(name)) {
            if (const auto it = aliases_.find(var); it != aliases_.end()) {
                // A receiver can now refer to either value.
                override_member(it->second, "*");
                override_member(target, "*");
            } else aliases_.emplace(var, target);
        }
    }
    // A later write in a sibling callback can invalidate an earlier use.
    // Only typed delayed initialization with the same class is admitted.
    for (const auto write : writes_) {
        const auto type = node_type(write);
        if (type == "variable_declarator") continue;
        if (type == "member_expression") { mutation_call(write); continue; }
        auto lhs = unwrap(field(write, type == "update_expression" || type == "unary_expression" ? "argument" : "left"));
        if (node_type(lhs) == "member_expression" || node_type(lhs) == "subscript_expression") {
            const auto key = field(lhs, "index");
            const auto member = node_type(lhs) == "member_expression" ?
                node_text(field(lhs, "property"), source_) :
                node_type(key) == "string" ? literal(node_text(key, source_)) : Word{};
            override_member(field(lhs, "object"), member, write);
            continue;
        }
        if (node_type(lhs) != "identifier") continue;
        auto* var = lookup(lhs);
        if (!var || var->invalid) continue;
        const auto constructor = constructed(field(write, "right"));
        if (type != "assignment_expression" || !ts_node_is_null(var->constructor) ||
            ts_node_is_null(var->type) || ts_node_is_null(constructor) ||
            node_text(constructor, source_) != node_text(var->type, source_)) var->invalid = true;
        else var->constructor = constructor;
    }
}

ScriptReceiver ScriptReceivers::resolve(TSNode callee) {
    auto object = unwrap(field(callee, "object"));
    const auto type = node_type(object);
    if (type == "this" || type == "super") {
        auto receiver = current_class(object);
        if (type == "super") receiver.origin = ScriptReceiver::Origin::base;
        return receiver;
    }
    if (type == "call_expression") return factory_result(object);
    if (type == "new_expression") return {constructed(object)};
    if (type == "member_expression") return {object, true};
    if (type != "identifier" || uncertain_.contains(node_text(object, source_))) return {};
    const auto* var = lookup(object);
    if (!var) return {object, true};
    if (var->invalid || var->declared > ts_node_start_byte(object)) return {};
    if (const auto changes = overrides_.find(var); changes != overrides_.end()) {
        if (changes->second.contains("*")) return {};
        const auto changed = changes->second.find(node_text(field(callee, "property"), source_));
        if (changed != changes->second.end()) {
            if (var->parameter || ts_node_is_null(var->constructor) || node_type(var->constructor) == "call_expression")
                return {};
            const auto assignment = adjacent_assignment(changed->second, callee, var->declared);
            if (ts_node_is_null(assignment)) return {};
            return {var->constructor, false, false, ScriptReceiver::Origin::replacement, assignment};
        }
    }
    if (node_type(var->constructor) == "call_expression") return factory_result(var->constructor);
    if (!ts_node_is_null(var->constructor)) return {var->constructor};
    if (hidden_type(var->type)) return {};
    if (var->parameter) return {var->type, false, true};
    return {};
}

} // namespace shin::context::structure
