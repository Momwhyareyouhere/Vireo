#pragma once

#include <span>
#include <string>

#include "talon/js/Realm.h"

// Shared helpers for the built-in library (Builtins*.cpp).
namespace talon::js::builtins {

inline Value arg(std::span<const Value> args, size_t i) { return i < args.size() ? args[i] : Value::undefined(); }

// Defines a constructor on the global object, linked with its prototype.
Function* defineConstructor(Realm& realm, const std::string& name, int length, Object* prototype, NativeFunction fn);

// A {value, done} iterator result.
Value iteratorResult(Realm& realm, Value value, bool done);

// console.log's rendering of a value ("[1, 2]", "{a: 1}", "hi").
std::string inspect(Realm& realm, const Value& v, int depth = 0);

void installText(Realm& realm);  // String, Number, Math, JSON, Date, URI functions
void installObjects(Realm& realm); // Object, Function, Array, Symbol, Error, Map, Set, Reflect, console, globals
void installRegExp(Realm& realm);
void installPromises(Realm& realm); // Promise, queueMicrotask, generators

} // namespace talon::js::builtins
