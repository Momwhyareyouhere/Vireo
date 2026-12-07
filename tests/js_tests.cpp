// The JavaScript engine (QuickJS-ng) as Vireo uses it: results rendered
// like console.log, errors, promise jobs, the time limit.
#include "Test.h"

#include "talon/script/Engine.h"

using namespace talon;
using test::expect;
using test::expectEqual;

int main()
{
    script::Engine engine;
    std::string logged;
    engine.console = [&](std::string_view level, std::string_view text) { logged += std::string(level) + ": " + std::string(text) + "\n"; };
    auto run = [&](const std::string& source) {
        engine.beginTask();
        auto r = engine.evaluate(source, "test", true);
        return r ? *r : "ERROR " + r.error();
    };

    expectEqual("arithmetic", run("1 + 2 * 3"), "7");
    expectEqual("strings are quoted", run("'a' + 1"), "'a1'");
    expectEqual("arrays", run("[1, [2, 3], 'x']"), "[ 1, [ 2, 3 ], 'x' ]");
    expectEqual("objects", run("({ a: 1, 'b-c': [] })"), "{ a: 1, 'b-c': [] }");
    expectEqual("empty", run("[[], {}]"), "[ [], {} ]");
    expectEqual("maps", run("new Map([[1, 'one']])"), "Map(1) { 1 => 'one' }");
    expectEqual("functions", run("function f() {}; f"), "[Function: f]");
    expectEqual("modern syntax", run("class A { #x = 2; get x() { return this.#x } }; const { x } = new A(); x ?? 0"), "2");
    expectEqual("regex", run("'2024-01-15'.match(/(?<y>\\d+)-(\\d+)/).groups.y"), "'2024'");
    expectEqual("BigInt", run("2n ** 64n"), "18446744073709551616n");
    expectEqual("typed arrays", run("Array.from(new Uint8Array([1, 2, 300]))"), "[ 1, 2, 44 ]");
    expectEqual("errors", run("null.x"), "ERROR TypeError: cannot read property 'x' of null (test:1:1)");
    expectEqual("syntax errors", run("let x = "), "ERROR SyntaxError: unexpected token in expression: '' (test:1:9)");
    expectEqual("thrown values", run("throw 'plain'"), "ERROR Uncaught plain");

    run("var order = []; Promise.resolve().then(() => order.push('job')); order.push('sync')");
    expectEqual("promise jobs run after the script", run("order"), "[ 'sync', 'job' ]");
    run("var awaited; (async () => { awaited = await Promise.resolve(42) })()");
    expectEqual("async functions", run("awaited"), "42");
    run("function* g() { yield 1; yield 2 }; var gen = [...g()]");
    expectEqual("generators", run("gen"), "[ 1, 2 ]");

    run("console.log('hi', 1, [1, 2], { a: 'b' }); console.error(new Error('bad'))");
    expectEqual("console", logged, "log: hi 1 [ 1, 2 ] { a: 'b' }\nerror: Error: bad\n");
    expectEqual("btoa/atob", run("atob(btoa('hello'))"), "'hello'");

    engine.timeLimit = std::chrono::milliseconds(100);
    auto stopped = run("while (true) {}");
    expect("runaway scripts are stopped", stopped.find("script stopped") != std::string::npos);
    expectEqual("the engine still works after", run("1 + 1"), "2");
    expectEqual("deep recursion is an error, not a crash", run("function r() { return r() } try { r() } catch (e) { e.name }"), "'RangeError'");

    return test::summary("js");
}
