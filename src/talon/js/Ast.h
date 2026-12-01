#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace talon::js {

enum class NodeKind : uint8_t {
    // Statements
    Program, VarDecl, Declarator, FunctionDecl, ClassDecl, Return, If, For, ForIn, ForOf, While, DoWhile, Break, Continue, Throw,
    Try, Switch, Case, Block, ExprStmt, Empty, Labeled, Debugger,
    // Expressions
    Number, String, Template, TaggedTemplate, Regex, Identifier, This, Super, NewTarget, Array, Object, Property, Function, Arrow,
    Class, ClassMember, Unary, Update, Binary, Logical, Assign, Conditional, Call, New, Member, OptionalChain, Sequence, Spread,
    Hole, Await, Yield, Boolean, Null, Undefined,
    // Patterns
    ArrayPattern, ObjectPattern, PatternProperty, AssignPattern, Rest,
};

// One syntax tree node. A single shape for every kind keeps the parser and
// the tree small; what each field means depends on the kind (see Parser.cpp).
struct Node {
    NodeKind kind;
    int line = 0;
    std::string text;     // identifier, operator, string value, label, var kind...
    double number = 0;
    Node* a = nullptr;
    Node* b = nullptr;
    Node* c = nullptr;
    Node* d = nullptr;
    std::vector<Node*> list;
    bool flag = false;    // computed member / prefix update / static member / ...
    bool flag2 = false;   // optional call or member / async / generator ...
    // Functions: facts found while parsing, so calls don't need to look.
    bool usesArguments = false;
    bool usesThisOrSuper = false;
    bool strict = false;
};

// A parsed script. Functions keep it alive (they point into its nodes).
struct Program {
    std::deque<Node> nodes; // stable addresses
    Node* root = nullptr;
    std::string name;
    std::vector<std::shared_ptr<const Program>> parts; // template substitutions parsed separately
};

} // namespace talon::js
