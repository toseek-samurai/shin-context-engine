#include "structure_syntax_detail.h"
#include <map>
#include <optional>
#include <set>
#include <tuple>

namespace shin::context::structure {
namespace {
using Names = std::map<std::string, std::string, std::less<>>;
using Domain = SyntaxRelationDomain;
using Text = std::string_view;

void register_type(Names& names, Text name, Text type) {
    if (name.empty()) return;
    auto [entry, fresh] = names.emplace(std::string(name), std::string(type));
    if (!fresh && entry->second != type) entry->second.clear();
}

Text identifier(TSNode node, Text content) {
    auto value = node_text(node, content);
    if (value.empty() || value.size() > 128 || value.find_first_not_of(
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_$") != value.npos) return {};
    return value;
}

Text simple(Text name) { return name.substr(name.find_last_of('.') + 1); }

// Keep same-type calls local. An overload, varargs, or a different arity
// could select another implementation (including an inherited one).
struct Method {
    int parameters, slot;
    Text parameter_type;
};
using Methods = std::map<Text, Method>;

// Even a class without an extends clause inherits Object overloads.
// For equals(T), require the plain argument to have the declared type.
// Object.wait(long[,int]) is final, so an overload is not unambiguous.
bool local_call(Text name, const Method& method, TSNode args, Text content,
                const Names& receivers, const std::set<Text>& shadowed) {
    if (method.parameters < 0 || method.parameters != list_arity(args)) return false;
    if (name == "wait" && (method.parameters == 1 || method.parameters == 2)) return false;
    if (name != "equals" || method.parameters != 1) return true;
    const auto arg = list_item(args, 0);
    if (node_type(arg) != "identifier" || method.parameter_type.empty()) return false;
    const auto value = identifier(arg, content);
    const auto it = receivers.find(value);
    return !shadowed.contains(value) && it != receivers.end() && it->second == method.parameter_type;
}

struct CallOwner {
    int slot = 0;
    bool deferred = false;
};

CallOwner named_caller(TSNode node, TSNode body, int slot) {
    bool deferred = false;
    for (unsigned depth = 0; depth < kPathDepthLimit && !ts_node_is_null(node); ++depth, node = parent(node)) {
        if (ts_node_eq(node, body)) return {slot, deferred};
        const auto kind = node_type(node);
        deferred |= kind == "lambda_expression" || kind == "anonymous_method_expression";
    }
    return {0, deferred};
}

int csharp_arity(TSNode declaration) {
    const auto parameters = field(declaration, "parameters");
    for (auto node = child(declaration, 0); !ts_node_is_null(node); node = ts_node_next_named_sibling(node))
        if (node_type(node) == "type_parameter_list" || node_type(node) == "explicit_interface_specifier") return 0;
    for (auto param = child(parameters, 0); !ts_node_is_null(param); param = ts_node_next_named_sibling(param))
        if (node_type(param) != "parameter" && node_type(param) != "comment") return 0;
    return list_arity(parameters) + 1;
}

Text type_spelling(TSNode node, Text content, bool java) {
    if (java || node_type(node) == "identifier") return identifier(node, content);
    auto spelling = node_text(node, content);
    if (node_type(node) != "qualified_name" || spelling.size() > 128 ||
        spelling.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.") != spelling.npos)
        return {};
    return spelling;
}

// A graph hop only carries file, method name and declaration line. Two
// classes on a single line can otherwise supply opposite halves of a path.
std::set<std::size_t> colliding_methods(const SyntaxFacts& facts) {
    std::map<std::pair<int, Text>, std::size_t> first;
    std::set<std::size_t> collisions;
    for (const auto& decl : facts.declarations) {
        if (decl.kind != "method") continue;
        const auto [it, unique] = first.try_emplace({decl.start_line, decl.name}, decl.byte_offset);
        if (!unique) {
            collisions.insert(it->second);
            collisions.insert(decl.byte_offset);
        }
    }
    return collisions;
}

template<class Visit> void walk(TSNode root, const Visit& visit) {
    TreeCursor cursor(root);
    for (;;) {
        auto node = ts_tree_cursor_current_node(cursor.get());
        if (visit(node) && ts_tree_cursor_goto_first_child(cursor.get())) continue;
        while (!ts_tree_cursor_goto_next_sibling(cursor.get()))
            if (!ts_tree_cursor_goto_parent(cursor.get())) return;
    }
}

struct TypedMembers {
    const Observations& out;
    const std::set<std::size_t>& collisions;
    bool java;
    std::string ns;
    Names imports;
    bool scoped_imports = false;
    bool contracts = false;

    std::string qualified(Text type) const {
        if (type.empty()) return {};
        if (const auto named = imports.find(type); named != imports.end()) return named->second;
        return ns.empty() ? std::string(type) : ns + "." + std::string(type);
    }

    Text receiver_type(TSNode type) const {
        if (contracts && java && node_type(type) == "generic_type") type = child(type, 0);
        return type_spelling(type, out.content, java);
    }

    void destination(TSNode node, Text role) const {
        if (node_type(node) != "string_literal") return;
        const auto name = literal(node_text(node, out.content), true);
        if (name != "." && name != "..") out.declaration(node, node, name, role);
    }

    // A wrapper may pass a topic object rather than a broker name. Only
    // transport the identity of an explicitly imported member. A literal
    // topic with identical spelling belongs to a different key space.
    std::string topic_symbol(TSNode node, const Names& fields, const Names& parameters,
                             const std::set<Text>& shadowed) const {
        if (node_type(node) != "field_access" || node_type(field(node, "object")) != "identifier") return {};
        const auto owner = identifier(field(node, "object"), out.content);
        const auto member = identifier(field(node, "field"), out.content);
        const auto found = imports.find(owner);
        if (found == imports.end() || found->second.empty() || fields.contains(owner) || parameters.contains(owner) ||
            shadowed.contains(owner) || member.empty() ||
            member.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != Text::npos)
            return {};
        auto symbol = found->second + "." + std::string(member);
        if (symbol.size() > 240) return {};
        return symbol;
    }

    // A constructor of a direct Spring ContainerProperties subclass
    // identifies the topic at super(...) and the listener at a separate
    // call. Never join statements from different constructors or branches.
    bool container_listener(TSNode ctor, const Names& fields) const {
        const auto body = field(ctor, "body");
        const auto init = list_item(body, 0);
        if (node_type(init) != "explicit_constructor_invocation" || node_type(field(init, "constructor")) != "super" ||
            list_arity(field(init, "arguments")) != 1) return false;
        const auto topic = list_item(field(init, "arguments"), 0);
        TSNode listener{};
        bool uncertain = false;
        walk(body, [&](TSNode n) {
            if (node_type(n) != "method_invocation" || identifier(field(n, "name"), out.content) != "setMessageListener")
                return true;
            const auto receiver = field(n, "object");
            const auto args = field(n, "arguments");
            const auto argument = node_type(list_item(args, 0));
            if (!ts_node_is_null(listener) || (!ts_node_is_null(receiver) && node_type(receiver) != "this") ||
                node_type(parent(n)) != "expression_statement" || !ts_node_eq(parent(parent(n)), body) ||
                list_arity(args) != 1 || (argument != "identifier" && argument != "object_creation_expression"))
                uncertain = true;
            listener = n;
            return true;
        });
        if (uncertain || ts_node_is_null(listener)) return false;
        const auto before = out.facts.declarations.size();
        if (node_type(topic) == "string_literal") {
            destination(topic, "kafka-container");
        } else {
            auto node = topic;
            const auto unwrap = [&](Text method) {
                if (node_type(node) != "method_invocation" || identifier(field(node, "name"), out.content) != method ||
                    list_arity(field(node, "arguments")) != 0) return false;
                node = field(node, "object");
                return true;
            };
            unwrap("toString");
            if (!unwrap("name")) return false;
            Names parameters;
            for (auto p = child(field(ctor, "parameters"), 0); !ts_node_is_null(p); p = ts_node_next_named_sibling(p))
                parameters.emplace(identifier(field(p, "name"), out.content), "");
            const auto symbol = topic_symbol(node, fields, parameters, {});
            if (symbol.empty()) return false;
            out.declaration(topic, node, symbol, "java-topic-consumer");
        }
        if (out.facts.declarations.size() == before) return false;
        // The registration span extends from the topic to the listener.
        out.facts.declarations.back().end_line = line_of(field(listener, "name"));
        return true;
    }

    // convertAndSend(message, postProcessor) uses the default destination.
    // Do not turn an arbitrary message string into a cross-project key.
    bool named_jms_send(TSNode args, int count, const Names& receivers, const Names& fields,
                        const std::set<Text>& shadowed) const {
        if (count == 3) return true;
        if (count != 2) return false;
        const auto value = list_item(args, 1);
        const auto kind = node_type(value);
        if (kind == "string_literal" || kind == "character_literal" || kind == "true" || kind == "false" ||
            kind.ends_with("_integer_literal") || kind.ends_with("_floating_point_literal")) return true;
        if (kind != "identifier") return false;
        const auto name = identifier(value, out.content);
        if (shadowed.contains(name)) return false;
        const auto& types = receivers.contains(name) ? receivers : fields;
        const auto it = types.find(name);
        return it != types.end() && (it->second == "String" || it->second == "Object");
    }

    void listeners(TSNode method) const {
        const auto modifiers = child(method, 0);
        if (node_type(modifiers) != "modifiers") return;
        for (auto a = child(modifiers, 0); !ts_node_is_null(a); a = ts_node_next_named_sibling(a)) {
            const auto name = node_text(field(a, "name"), out.content);
            const auto type = imports.contains(name) ? qualified(name) : std::string(name);
            const bool kafka = type == "org.springframework.kafka.annotation.KafkaListener";
            if (!kafka && type != "org.springframework.jms.annotation.JmsListener") continue;
            TSNode target{};
            for (auto pair = child(field(a, "arguments"), 0); !ts_node_is_null(pair); pair = ts_node_next_named_sibling(pair)) {
                if (node_text(field(pair, "key"), out.content) != (kafka ? "topics" : "destination")) continue;
                if (!ts_node_is_null(target)) { target = {}; break; }
                target = field(pair, "value");
            }
            destination(target, kafka ? "kafka-consumer" : "jms-consumer");
        }
    }

    void method(TSNode fn, const std::string& owner, const Names& fields, const Methods& local_methods, bool partial, int slot) const {
        auto name = identifier(field(fn, "name"), out.content);
        if (name.empty()) return;
        const auto scope = "member:" + owner;
        auto body = field(fn, "body");
        if (ts_node_is_null(body)) return;
        Names receivers;
        const auto parameters = field(fn, "parameters");
        for (auto param = child(parameters, 0); !ts_node_is_null(param); param = ts_node_next_named_sibling(param))
            register_type(receivers, identifier(field(param, "name"), out.content),
                          receiver_type(field(param, "type")));
        // A local, lambda or pattern may shadow a receiver. Suppress that
        // spelling throughout the method instead of guessing a flow scope.
        std::set<Text> shadowed;
        std::vector<TSNode> calls;
        walk(body, [&](TSNode n) {
            const auto kind = node_type(n);
            if (kind == "class_declaration" || kind == "class_body" || kind == "local_function_statement" ||
                (java && (kind == "record_declaration" || kind == "enum_declaration" || kind == "interface_declaration"))) {
                shadowed.insert(identifier(field(n, "name"), out.content));
                return false;
            }
            if (kind == "variable_declarator" || kind == "parameter" || kind == "formal_parameter" ||
                kind == "enhanced_for_statement" || kind == "catch_formal_parameter" || kind == "resource" ||
                kind == "catch_declaration" || kind == "declaration_expression" || kind == "declaration_pattern" ||
                kind == "var_pattern" || kind == "from_clause")
                shadowed.insert(identifier(field(n, "name"), out.content));
            if (kind == "foreach_statement") shadowed.insert(identifier(field(n, "left"), out.content));
            if (kind == "implicit_parameter") shadowed.insert(identifier(n, out.content));
            if (java && (kind == "record_pattern_component" || kind == "type_pattern"))
                shadowed.insert(identifier(list_item(n, 1), out.content));
            if (java && kind == "instanceof_expression")
                shadowed.insert(identifier(field(n, "name"), out.content));
            if (kind == "lambda_expression" || kind == "anonymous_method_expression") {
                auto params = field(n, "parameters");
                if (node_type(params) == "identifier") shadowed.insert(identifier(params, out.content));
                for (auto p = child(params, 0); !ts_node_is_null(p); p = ts_node_next_named_sibling(p))
                    shadowed.insert(identifier(node_type(p) == "identifier" ? p : field(p, "name"), out.content));
            }
            if ((java && kind == "method_invocation") ||
                (!java && (kind == "invocation_expression" || kind == "member_access_expression")))
                calls.push_back(n);
            return true;
        });
        std::set<std::tuple<int, int, int, bool>> local_sites;
        for (const auto n : calls) {
            if (out.exhausted()) return;
            const auto type = node_type(n);
            if (!java && type == "invocation_expression") {
                auto callee = field(n, "function");
                const auto arguments = field(n, "arguments");
                const auto verb = identifier(field(callee, "name"), out.content);
                if (verb == "MapGet" || verb == "MapPost" || verb == "MapPut" || verb == "MapDelete" || verb == "MapPatch") {
                    if (contracts) {
                        const auto receiver = identifier(field(callee, "expression"), out.content);
                        const auto declared = receivers.find(receiver);
                        const auto path = child(child(arguments, 0), 0);
                        if (!shadowed.contains(receiver) && declared != receivers.end() &&
                            (declared->second == "WebApplication" || declared->second == "IEndpointRouteBuilder") &&
                            node_type(path) == "string_literal") {
                            auto method = std::string(verb.substr(3));
                            for (char& c : method) if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
                            const auto value = node_text(path, out.content);
                            if (value.size() > 2 && value.front() == '"' && value.back() == '"')
                                route(out, path, method, value.substr(1, value.size()-2), "http-handler-hint");
                        }
                    }
                    const auto handler = child(child(arguments, 1), 0);
                    const auto target = identifier(handler, out.content);
                    if (node_type(handler) == "identifier" && !shadowed.contains(target) && !receivers.contains(target))
                        out.relation(Domain::typed_member, handler, target, false, scope, "source-handler");
                }
                const auto object = field(callee, "expression");
                const bool local = node_type(callee) == "identifier";
                const bool self = node_text(object, out.content) == "this";
                const auto target = local ? identifier(callee, out.content) : verb;
                const auto argument_count = list_arity(arguments) + 1;
                if (target.empty() || !argument_count) continue;
                std::string target_scope;
                if (local || self) {
                    if ((!partial && !local_methods.contains(target)) ||
                        (local && (shadowed.contains(target) || receivers.contains(target) || fields.contains(target)))) continue;
                    target_scope = scope;
                } else {
                    if (scoped_imports) continue;
                    auto receiver = identifier(object, out.content);
                    const bool explicit_field = node_type(object) == "member_access_expression" &&
                        node_text(field(object, "expression"), out.content) == "this";
                    if (explicit_field) receiver = identifier(field(object, "name"), out.content);
                    if (receiver.empty() || (!explicit_field && shadowed.contains(receiver))) continue;
                    const auto& types = !explicit_field && receivers.contains(receiver) ? receivers : fields;
                    const auto declared = types.find(receiver);
                    if (declared == types.end() || declared->second.empty() || imports.contains(declared->second)) continue;
                    target_scope = "member:cs-receiver:" + ns + ":" + declared->second;
                }
                const auto owner_slot = named_caller(n, body, slot);
                if (!owner_slot.slot) continue;
                const auto before = out.facts.relations.size();
                out.relation(Domain::typed_member, callee, target, false, target_scope,
                             owner_slot.deferred ? "source-deferred-call" : "source-call");
                if (out.facts.relations.size() > before) {
                    out.facts.relations.back().caller = owner_slot.slot;
                    out.facts.relations.back().member_arity = argument_count;
                }
                continue;
            }
            const auto variable = field(n, java ? "object" : "expression");
            if (java && (ts_node_is_null(variable) || node_type(variable) == "this")) {
                const auto id = field(n, "name");
                const auto member = identifier(id, out.content);
                const auto found = local_methods.find(member);
                if (found == local_methods.end() ||
                    !local_call(member, found->second, field(n, "arguments"), out.content, receivers, shadowed))
                    continue;
                const auto caller = named_caller(n, body, slot);
                const int target = found->second.slot, line = line_of(id);
                if (out.facts.java_calls.size() >= kObservationLimit) {
                    out.facts.java_calls_limited = true;
                } else if (local_sites.emplace(target, caller.slot, line, caller.deferred).second) {
                    out.facts.java_calls.push_back({target, caller.slot, line, caller.deferred});
                }
                continue;
            }
            if (node_type(variable) != "identifier") continue;
            auto receiver = identifier(variable, out.content);
            auto member = identifier(field(n, "name"), out.content);
            if (receiver.empty() || member.empty() || shadowed.contains(receiver)) continue;
            const auto& types = receivers.contains(receiver) ? receivers : fields;
            if (!types.contains(receiver)) continue;
            const auto& declared = types.find(receiver)->second;
            if (java) {
                if (!imports.contains(declared)) continue;
                const auto target = qualified(declared);
                const auto args = field(n, "arguments");
                const auto count = list_arity(args);
                if (contracts && count >= 2) {
                    const auto destination_arg = list_item(args, 0);
                    if (member == "send" && target == "org.springframework.kafka.core.KafkaTemplate")
                        destination(destination_arg, "kafka-producer");
                    if ((member == "send" || member == "sendRequest" || member == "sendReq") &&
                        (target.ends_with("Template") || target.ends_with("Producer") || target.ends_with("Sender"))) {
                        const auto symbol = topic_symbol(destination_arg, fields, receivers, shadowed);
                        if (!symbol.empty()) out.declaration(destination_arg, destination_arg, symbol, "java-topic-producer");
                    }
                    if (member == "convertAndSend" && target == "org.springframework.jms.core.JmsTemplate" &&
                        named_jms_send(args, count, receivers, fields, shadowed))
                        destination(destination_arg, "jms-producer");
                }
                if (!target.empty() && count >= 0) {
                    const auto before = out.facts.relations.size();
                    const auto caller = named_caller(n, body, slot);
                    out.relation(Domain::typed_member, n, member, false, "member:java:" + target,
                                 caller.deferred ? "source-deferred-call" : "source-call");
                    if (out.facts.relations.size() > before) {
                        out.facts.relations.back().caller = caller.slot;
                        out.facts.relations.back().member_arity = count + 1;
                    }
                }
            } else if (!declared.empty() && !ts_node_eq(n, field(parent(n), "function"))) {
                out.relation(Domain::typed_member, n, member, false, "member:property:" + declared, "source-member");
            }
        }
    }

    // An absent or explicitly empty prefix contributes no bytes. An
    // unknown prefix must prevent a match against the method path alone.
    std::optional<Text> mapping(TSNode owner, Text annotation) const {
        // An absent class prefix is valid. An absent verb annotation must
        // never manufacture a handler at the class path.
        const auto absent = annotation == "RequestMapping" ? std::optional<Text>{Text{}} : std::nullopt;
        const auto modifiers = child(owner, 0);
        if (node_type(modifiers) != "modifiers") return absent;
        for (auto a = child(modifiers, 0); !ts_node_is_null(a); a = ts_node_next_named_sibling(a)) {
            const auto name = node_text(field(a, "name"), out.content);
            if (simple(name) != annotation) continue;
            const Text resolved = imports.contains(name) ? Text(imports.find(name)->second) : name;
            if (resolved != annotation && resolved != "org.springframework.web.bind.annotation." + std::string(annotation))
                return std::nullopt;
            const auto args = field(a, "arguments");
            const auto count = ts_node_is_null(args) ? 0 : list_arity(args);
            if (count == 0) return Text{};
            if (count < 0 || count > (contracts ? 6 : 1)) return std::nullopt;
            TSNode arg{};
            for (int i = 0; i < count; ++i) {
                auto item = list_item(args, static_cast<unsigned>(i));
                if (node_type(item) == "element_value_pair") {
                    const auto key = node_text(field(item, "key"), out.content);
                    if (contracts && (key == "produces" || key == "consumes" || key == "params" ||
                                      key == "headers" || key == "name")) continue;
                    if (key != "value" && key != "path") return std::nullopt;
                    item = field(item, "value");
                } else if (count != 1) return std::nullopt;
                if (!ts_node_is_null(arg)) return std::nullopt;
                arg = item;
            }
            if (ts_node_is_null(arg)) return Text{};
            if (node_type(arg) != "string_literal") return std::nullopt;
            const auto literal = node_text(arg, out.content);
            if (literal.size() < 2 || literal.starts_with("\"\"\"") ||
                literal.find_first_of("\\$") != Text::npos) return std::nullopt;
            return literal.substr(1, literal.size() - 2);
        }
        return absent;
    }

    void type(TSNode node) const {
        const auto name = identifier(field(node, "name"), out.content);
        if (name.empty()) return;
        const auto qualified_name = java ? qualified(name) : ns.empty() ? std::string(name) : ns + "." + std::string(name);
        const auto owner = std::string(java ? "java:" : "cs:") + qualified_name;
        const auto body = field(node, "body");
        Names fields;
        Methods local_methods;
        std::set<Text> inherited_methods;
        std::map<uint32_t, int> declarations;
        bool partial = false;
        bool inherited = false;
        bool generic = false;
        for (auto item = child(node, 0); !ts_node_is_null(item); item = ts_node_next_named_sibling(item)) {
            if (node_type(item) == "modifier" && node_text(item, out.content) == "partial") partial = true;
            if (!java && node_type(item) == "type_parameter_list") generic = true;
            if (!java && node_type(item) == "base_list") {
                inherited = true;
                for (auto base = child(item, 0); !ts_node_is_null(base); base = ts_node_next_named_sibling(base)) {
                    if (scoped_imports || node_type(node) == "interface_declaration") break;
                    const auto target = type_spelling(base, out.content, false);
                    if (!target.empty() && !imports.contains(target))
                        out.relation(Domain::typed_member, base, target, false,
                                     "member:cs-receiver:" + ns + ":" + std::string(target), "source-implements");
                }
            }
            // A base type could contribute a more specific overload of the
            // same arity. Resolving it requires a Java type hierarchy.
            if (java && (node_type(item) == "superclass" || node_type(item) == "super_interfaces" ||
                         node_type(item) == "extends_interfaces")) inherited = true;
            if (java && node_type(item) == "super_interfaces") {
                auto list = child(item, 0);
                for (auto t = child(list, 0); !ts_node_is_null(t); t = ts_node_next_named_sibling(t)) {
                    auto contract = qualified(identifier(t, out.content));
                    if (!contract.empty())
                        out.relation(Domain::typed_member, t, contract, false, "java-qualified-type", "source-implements");
                }
            }
        }
        if (!java) {
            const auto before = out.facts.relations.size();
            out.relation(Domain::typed_member, node, qualified_name, true, "csharp-type");
            if (out.facts.relations.size() > before) {
                bool conditional = false;
                for (auto item = child(body, 0); !ts_node_is_null(item); item = ts_node_next_named_sibling(item))
                    if (node_type(item).starts_with("preproc_if")) { conditional = true; break; }
                out.facts.relations.back().csharp_type_flags = (partial ? csharp_partial : 0) |
                    (inherited ? csharp_has_bases : 0) | (generic ? csharp_generic : 0) |
                    (node_type(node) == "interface_declaration" ? csharp_interface : 0) |
                    (conditional ? csharp_conditional_members : 0);
            }
        }
        for (auto d = child(body, 0); !ts_node_is_null(d); d = ts_node_next_named_sibling(d)) {
            if (node_type(d) == "method_declaration") {
                const auto method_name = identifier(field(d, "name"), out.content);
                const auto before = out.facts.relations.size();
                out.relation(Domain::typed_member, d, method_name, true, "member:" + owner);
                if (before == out.facts.relations.size()) continue;
                const int slot = static_cast<int>(before + 1);
                if (collisions.contains(ts_node_start_byte(field(d, "name")))) {
                    // Keep the declaration as an overload competitor, but
                    // give it neither a usable arity nor a caller slot.
                    local_methods[method_name].parameters = -1;
                    continue;
                }
                declarations.emplace(ts_node_start_byte(d), slot);
                if (!java) {
                    // Object can supply a competing Equals overload.
                    const auto count = method_name == "Equals" || method_name == "ReferenceEquals" ? 0 : csharp_arity(d);
                    out.facts.relations.back().member_arity = count;
                    local_methods.try_emplace(method_name, Method{count, slot, {}});
                    continue;
                }
                const auto params = field(d, "parameters");
                const auto count = list_arity(params);
                // One unknown arity keeps the whole imported overload set
                // ambiguous. We cannot inspect declarations on base types.
                const bool inherited_overload = inherited && !inherited_methods.insert(method_name).second;
                if (!inherited_overload && method_name != "equals" && method_name != "wait")
                    out.facts.relations.back().member_arity = count + 1;
                if (inherited) continue;
                const auto param = identifier(field(child(params, 0), "type"), out.content);
                const auto [it, unique] = local_methods.emplace(method_name, Method{count, slot, param});
                if (!unique) it->second.parameters = -1;
            }
            if (node_type(d) == "field_declaration") {
                auto declaration = java ? d : child(d, 0);
                if (!java) while (!ts_node_is_null(declaration) && node_type(declaration) != "variable_declaration")
                    declaration = ts_node_next_named_sibling(declaration);
                auto type_name = receiver_type(field(declaration, "type"));
                for (auto v = child(declaration, 0); !ts_node_is_null(v); v = ts_node_next_named_sibling(v))
                    if (node_type(v) == "variable_declarator")
                        register_type(fields, identifier(field(v, "name"), out.content), type_name);
            }
            if (!java && node_type(d) == "property_declaration")
                out.relation(Domain::typed_member, d, identifier(field(d, "name"), out.content), true,
                             "member:property:" + std::string(name));
        }
        const auto base = java ? mapping(node, "RequestMapping") : Text{};
        const bool container = java && contracts &&
            qualified(identifier(child(field(node, "superclass"), 0), out.content)) ==
                "org.springframework.kafka.listener.ContainerProperties";
        const auto overrides_listener = [&] {
            for (auto d = child(body, 0); !ts_node_is_null(d); d = ts_node_next_named_sibling(d))
                if (node_type(d) == "method_declaration" && identifier(field(d, "name"), out.content) == "setMessageListener")
                    return true;
            return false;
        };
        const bool custom_listener = container && overrides_listener();
        for (auto d = child(body, 0); !ts_node_is_null(d) && !out.exhausted(); d = ts_node_next_named_sibling(d)) {
            if (container && node_type(d) == "constructor_declaration" && (custom_listener || !container_listener(d, fields)))
                out.facts.unverified_kafka_listener = true;
            if (node_type(d) != "method_declaration") continue;
            const auto decl = declarations.find(ts_node_start_byte(d));
            if (decl == declarations.end()) continue;
            if (java && contracts) listeners(d);
            method(d, owner, fields, local_methods, partial, decl->second);
            if (!java || !base || node_type(child(d, 0)) != "modifiers") continue;
            for (const auto& [tag, verb] : {std::pair{"GetMapping", "GET"}, {"PostMapping", "POST"},
                    {"PutMapping", "PUT"}, {"PatchMapping", "PATCH"}, {"DeleteMapping", "DELETE"}}) {
                const auto part = mapping(d, tag);
                if (part && (part->starts_with('/') || (contracts && part->empty() && !base->empty())))
                    route(out, field(d, "name"), verb, std::string(*base) + std::string(*part), "http-handler");
            }
        }
    }

    void declarations(TSNode list, unsigned depth) const {
        if (depth == kPathDepthLimit) return;
        for (auto n = child(list, 0); !ts_node_is_null(n) && !out.exhausted(); n = ts_node_next_named_sibling(n)) {
            const auto kind = node_type(n);
            if (kind == "class_declaration" || kind == "interface_declaration" || kind == "record_declaration" ||
                (!java && kind == "struct_declaration")) {
                // A member type takes precedence over an import, but only
                // within this owner. Keep sibling declarations independent.
                std::optional<TypedMembers> local;
                if (java) {
                    for (auto member = child(field(n, "body"), 0); !ts_node_is_null(member);
                         member = ts_node_next_named_sibling(member)) {
                        const auto type = node_type(member);
                        if (type != "class_declaration" && type != "interface_declaration" &&
                            type != "record_declaration" && type != "enum_declaration" &&
                            type != "annotation_type_declaration") continue;
                        const auto name = identifier(field(member, "name"), out.content);
                        if (!imports.contains(name) && !name.ends_with("Mapping")) continue;
                        if (!local) local.emplace(*this);
                        local->imports[std::string(name)].clear();
                    }
                }
                (local ? *local : *this).type(n);
            } else if (!java && kind == "namespace_declaration") {
                const auto name = type_spelling(field(n, "name"), out.content, false);
                if (name.empty()) continue;
                TypedMembers nested = *this;
                nested.ns = ns.empty() ? std::string(name) : ns + "." + std::string(name);
                const auto body = field(n, "body");
                for (auto item = child(body, 0); !ts_node_is_null(item); item = ts_node_next_named_sibling(item))
                    if (node_type(item) == "using_directive" || node_type(item) == "extern_alias_directive")
                        nested.scoped_imports = true;
                nested.declarations(body, depth + 1);
            }
        }
    }
};
} // namespace

void inspect_member_links(const Observations& out, TSNode root, bool contracts) {
    const bool java = out.facts.language == "java";
    const auto collisions = colliding_methods(out.facts);
    TypedMembers members{out, collisions, java, out.facts.package_name, {}};
    members.contracts = contracts;
    if (java) for (const auto& imp : out.facts.imports)
        register_type(members.imports, simple(imp.target), imp.target);
    for (auto n = child(root, 0); !ts_node_is_null(n); n = ts_node_next_named_sibling(n)) {
        auto kind = node_type(n);
        // Java top-level types shadow simple annotation names in the entire
        // compilation unit, even when declared after the annotated class.
        if (java && (kind == "annotation_type_declaration" || kind == "class_declaration" ||
                     kind == "interface_declaration" || kind == "record_declaration" || kind == "enum_declaration")) {
            const auto name = identifier(field(n, "name"), out.content);
            if (name.ends_with("Mapping")) register_type(members.imports, name, "");
        }
        if (!java && kind == "file_scoped_namespace_declaration")
            members.ns = node_text(field(n, "name"), out.content);
        if (!java && kind == "using_directive" && ts_node_named_child_count(n) > 1) {
            const auto alias = identifier(field(n, "name"), out.content);
            if (!alias.empty()) register_type(members.imports, alias, "");
        }
        if (!java && kind == "using_directive" && ts_node_named_child_count(n) == 1 && out.facts.imports.size() < 128) {
            const auto name = node_text(child(n, 0), out.content);
            if (name.size() <= 256 && node_text(n, out.content).starts_with("using ") &&
                !node_text(n, out.content).starts_with("using static "))
                out.facts.imports.push_back({std::string(name), false, line_of(n)});
        }
    }
    members.declarations(root, 0);
    if (!java) out.facts.package_name = members.ns;
    // Declarations, external references and routes take precedence. Losing
    // optional same-class edges does not invalidate their syntax ranges.
    const auto used = out.facts.declarations.size() + out.facts.relations.size() + out.facts.method_calls.size();
    const auto available = kObservationLimit - std::min(kObservationLimit, used);
    if (out.facts.java_calls.size() > available) {
        out.facts.java_calls.resize(available);
        out.facts.java_calls_limited = true;
    }
}
} // namespace shin::context::structure
