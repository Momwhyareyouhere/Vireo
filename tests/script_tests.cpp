// Page scripts: the DOM API as JavaScript sees it, and pages re-rendering
// after scripts change them.
#include "Test.h"

#include <thread>

#include "talon/Page.h"

using namespace talon;
using test::expect;
using test::expectEqual;

namespace {

class FixedFont final : public layout::Font {
public:
    float measure(std::string_view text) const override { return static_cast<float>(text.size()) * 8; }
    float ascent() const override { return 12.8f; }
    float descent() const override { return 3.2f; }
    float lineSpacing() const override { return 20; }
    float size() const override { return 16; }
};

class FixedFonts final : public layout::FontProvider {
public:
    const layout::Font& font(const layout::FontDescription&) override { return m_font; }

private:
    FixedFont m_font;
};

FixedFonts fonts;

std::unique_ptr<Page> pageFrom(const std::string& html)
{
    net::Response response;
    response.url = *net::URL::parse("https://test.example/dir/page.html?q=1#top");
    response.status = 200;
    response.headers.add("Content-Type", "text/html");
    response.body = "<!doctype html><html><head><title>T</title></head><body style='margin:0'>" + html;
    return Page::fromResponse(std::move(response), fonts, { 800, 600 }, Page::Subresources::None);
}

// Evaluates an expression in a page, rendered like console.log.
std::string eval(Page& page, const std::string& source)
{
    auto result = page.evaluateScript(source);
    return result ? *result : "ERROR " + result.error();
}

std::string bodyText(Page& page) { return eval(page, "document.body.textContent"); }

} // namespace

int main()
{
    // --- Scripts run during load and change the page ---
    {
        auto page = pageFrom("<p id=greeting>Hello</p><script>document.getElementById('greeting').textContent = 'Hi from JS'</script>");
        expectEqual("script changed the text", eval(*page, "document.getElementById('greeting').textContent"), "'Hi from JS'");
        bool shown = false;
        for (const auto& item : page->displayList().items)
            shown = shown || item.text.find("Hi from JS") != std::string::npos;
        expect("the change is rendered", shown);
    }
    {
        auto page = pageFrom("<ul id=list></ul><script>"
                             "const list = document.getElementById('list');"
                             "for (const name of ['a', 'b', 'c']) { const li = document.createElement('li'); li.textContent = name; li.className = 'item'; list.appendChild(li) }"
                             "</script>");
        expectEqual("created elements", eval(*page, "document.querySelectorAll('#list li.item').length"), "3");
        expectEqual("their text", eval(*page, "[...document.querySelectorAll('li')].map(li => li.textContent).join()"), "'a,b,c'");
        expectEqual("innerHTML", eval(*page, "document.getElementById('list').innerHTML"),
                    "'<li class=\"item\">a</li><li class=\"item\">b</li><li class=\"item\">c</li>'");
    }

    // --- Querying and traversal ---
    auto page = pageFrom("<div id=main class='box big'><p class=intro>One <b>bold</b> word</p><p>Two</p><a href='other.html' data-user-id=7>link</a>"
                         "<input id=field value=start><input type=checkbox id=box checked><select id=sel><option>x<option value=y selected>Y</select></div>");
    Page& p = *page;
    expectEqual("getElementById + tagName", eval(p, "document.getElementById('main').tagName"), "'DIV'");
    expectEqual("querySelector", eval(p, "document.querySelector('.intro b').textContent"), "'bold'");
    expectEqual("children", eval(p, "document.getElementById('main').children.length"), "6");
    expectEqual("firstElementChild / nextElementSibling", eval(p, "document.querySelector('#main').firstElementChild.nextElementSibling.textContent"), "'Two'");
    expectEqual("parentNode", eval(p, "document.querySelector('b').parentNode.className"), "'intro'");
    expectEqual("closest", eval(p, "document.querySelector('b').closest('div').id"), "'main'");
    expectEqual("matches", eval(p, "document.querySelector('p').matches('.intro')"), "true");
    expectEqual("getElementsByTagName", eval(p, "document.getElementsByTagName('p').length"), "2");
    expectEqual("getElementsByClassName", eval(p, "document.getElementsByClassName('box big').length"), "1");
    expectEqual("wrappers are stable", eval(p, "document.body === document.body && document.querySelector('p') === document.getElementsByTagName('p')[0]"), "true");
    expectEqual("textContent of a subtree", eval(p, "document.querySelector('.intro').textContent"), "'One bold word'");
    expectEqual("nodeType / nodeName", eval(p, "[document.nodeType, document.body.nodeType, document.body.firstChild.nodeName]"), "[ 9, 1, 'DIV' ]");
    expectEqual("text nodes", eval(p, "document.querySelector('.intro').firstChild.nodeValue"), "'One '");
    expectEqual("instanceof", eval(p, "document.body instanceof HTMLElement && document.body instanceof Node"), "true");
    expectEqual("bad selector", eval(p, "try { document.querySelector('##') } catch (e) { e.name }"), "'SyntaxError'");

    // --- Attributes, classList, dataset, style ---
    expectEqual("href is resolved", eval(p, "document.querySelector('a').href"), "'https://test.example/dir/other.html'");
    expectEqual("getAttribute keeps it raw", eval(p, "document.querySelector('a').getAttribute('href')"), "'other.html'");
    expectEqual("dataset", eval(p, "document.querySelector('a').dataset.userId"), "'7'");
    eval(p, "document.querySelector('a').dataset.extraInfo = 'x'");
    expectEqual("dataset write", eval(p, "document.querySelector('a').getAttribute('data-extra-info')"), "'x'");
    eval(p, "const m = document.getElementById('main'); m.classList.add('new'); m.classList.remove('big'); m.classList.toggle('box')");
    expectEqual("classList", eval(p, "document.getElementById('main').className"), "'new'");
    expectEqual("classList.contains", eval(p, "document.getElementById('main').classList.contains('new')"), "true");
    eval(p, "document.querySelector('p').style.backgroundColor = 'red'; document.querySelector('p').style.marginTop = '5px'");
    expectEqual("style writes the attribute", eval(p, "document.querySelector('p').getAttribute('style')"), "'background-color: red; margin-top: 5px;'");
    expectEqual("style reads it back", eval(p, "document.querySelector('p').style.marginTop"), "'5px'");
    eval(p, "document.querySelector('p').setAttribute('title', 'tip')");
    expectEqual("setAttribute", eval(p, "document.querySelector('p').title"), "'tip'");
    expectEqual("hasAttribute / removeAttribute", eval(p, "const q = document.querySelector('p'); q.removeAttribute('title'); q.hasAttribute('title')"), "false");

    // --- Form controls ---
    expectEqual("input value", eval(p, "document.getElementById('field').value"), "'start'");
    eval(p, "document.getElementById('field').value = 'typed by js'");
    expectEqual("value is the control's", eval(p, "document.getElementById('field').value"), "'typed by js'");
    expectEqual("checked", eval(p, "document.getElementById('box').checked"), "true");
    expectEqual("select value", eval(p, "document.getElementById('sel').value + ' ' + document.getElementById('sel').selectedIndex"), "'y 1'");
    eval(p, "document.getElementById('sel').selectedIndex = 0");
    expectEqual("select change", eval(p, "document.getElementById('sel').value"), "'x'");

    // --- Tree changes ---
    eval(p, "const extra = document.createElement('section'); extra.innerHTML = '<h2>Title</h2><p>Body <i>text</i></p>'; document.body.append(extra, 'tail')");
    expectEqual("innerHTML parses", eval(p, "document.querySelector('section h2').textContent + document.querySelector('section i').textContent"), "'Titletext'");
    expectEqual("append with strings", eval(p, "document.body.lastChild.nodeValue"), "'tail'");
    eval(p, "document.querySelector('section').remove()");
    expectEqual("remove", eval(p, "document.querySelector('section')"), "null");
    eval(p, "const b = document.querySelector('b'); b.replaceWith(document.createTextNode('plain'))");
    expectEqual("replaceWith", eval(p, "document.querySelector('.intro').innerHTML"), "'One plain word'");
    eval(p, "document.querySelector('.intro').insertAdjacentHTML('beforeend', '<em>!</em>')");
    expectEqual("insertAdjacentHTML", eval(p, "document.querySelector('.intro em').textContent"), "'!'");
    expectEqual("cloneNode", eval(p, "const c = document.querySelector('.intro').cloneNode(true); [c.isConnected, c.querySelector('em').textContent]"), "[ false, '!' ]");
    expectEqual("cycles are refused", eval(p, "try { const d = document.getElementById('main'); d.querySelector('p').appendChild(d) } catch (e) { 'refused' }"), "'refused'");
    expectEqual("fragments", eval(p, "const f = document.createDocumentFragment(); f.appendChild(document.createElement('hr')); f.appendChild(document.createElement('hr')); document.body.appendChild(f); document.querySelectorAll('hr').length"), "2");
    expectEqual("outerHTML", eval(p, "document.querySelector('hr').outerHTML"), "'<hr>'");
    expect("the page restyles after script changes", p.afterScripts());
    expect("and only when needed", !p.afterScripts());
    bool rendered = false;
    for (const auto& item : p.displayList().items)
        rendered = rendered || item.text.find("plain") != std::string::npos;
    expect("changes are drawn", rendered);

    // --- Layout and computed style ---
    {
        auto lp = pageFrom("<div id=b style='width:200px;height:50px;margin-left:10px;display:flex'></div><span id=s>abc</span>");
        expectEqual("getBoundingClientRect", eval(*lp, "const r = document.getElementById('b').getBoundingClientRect(); [r.left, r.top, r.width, r.height]"),
                    "[ 10, 0, 200, 50 ]");
        expectEqual("offsetWidth", eval(*lp, "document.getElementById('b').offsetWidth"), "200");
        expectEqual("layout follows script changes", eval(*lp, "const el = document.getElementById('b'); el.style.width = '300px'; el.offsetWidth"), "300");
        expectEqual("getComputedStyle", eval(*lp, "getComputedStyle(document.getElementById('b')).display"), "'flex'");
        expectEqual("computed defaults", eval(*lp, "getComputedStyle(document.getElementById('s')).getPropertyValue('display')"), "'inline'");
    }

    // --- window, location, document properties ---
    expectEqual("location", eval(p, "[location.pathname, location.search, location.hash, location.host]"), "[ '/dir/page.html', '?q=1', '#top', 'test.example' ]");
    expectEqual("window aliases", eval(p, "window === globalThis && self === window && document.defaultView === window"), "true");
    expectEqual("document.title", eval(p, "document.title"), "'T'");
    eval(p, "document.title = 'Changed'");
    expectEqual("document.title set", eval(p, "document.title"), "'Changed'");
    expectEqual("innerWidth", eval(p, "innerWidth + 'x' + innerHeight"), "'800x600'");
    expectEqual("navigator", eval(p, "navigator.userAgent.includes('Vireo') && navigator.language"), "'en-US'");
    expectEqual("localStorage", eval(p, "localStorage.setItem('k', 1); [localStorage.getItem('k'), localStorage.length, localStorage.getItem('none')]"), "[ '1', 1, null ]");
    expectEqual("btoa/atob", eval(p, "atob(btoa('hello, world'))"), "'hello, world'");
    expectEqual("matchMedia", eval(p, "[matchMedia('(min-width: 600px)').matches, matchMedia('(max-width: 600px)').matches]"), "[ true, false ]");
    expectEqual("readyState", eval(p, "document.readyState"), "'complete'");
    eval(p, "location.href = 'next.html'");
    auto navigation = p.takeNavigation();
    expect("location.href navigates", navigation && navigation->url.serialize() == "https://test.example/dir/next.html");
    eval(p, "scrollTo(0, 120)");
    auto scroll = p.takeScrollRequest();
    expect("scrollTo asks the window", scroll && *scroll == 120);

    // --- Events and timers ---
    {
        auto ev = pageFrom("<form id=f action='/go'><input id=i name=q></form><button id=b>x</button><p id=log></p><script>"
                           "var fired = 0, loaded = [];"
                           "document.getElementById('b').addEventListener('click', e => { e.target.textContent = 'clicked'; e.preventDefault() });"
                           "document.body.addEventListener('click', e => { document.getElementById('log').textContent = 'bubbled from ' + e.target.id });"
                           "document.getElementById('f').addEventListener('submit', e => e.preventDefault());"
                           "document.getElementById('i').oninput = () => fired += 100;"
                           "setTimeout(() => fired++, 0); setTimeout(() => fired += 10, 50); var tick = setInterval(() => { if (++fired > 1000) clearInterval(tick) }, 3600000);"
                           "addEventListener('DOMContentLoaded', () => loaded.push('dom')); window.onload = () => loaded.push('load');"
                           "</script>");
        expectEqual("DOMContentLoaded and load", eval(*ev, "loaded"), "[ 'dom', 'load' ]");
        expectEqual("zero-delay timers run during load", eval(*ev, "fired"), "1");
        const dom::Element* button = ev->elementById("b");
        expect("a listener can prevent the default", button && !ev->dispatchEvent(button, "click"));
        expectEqual("the listener ran", eval(*ev, "document.getElementById('b').textContent"), "'clicked'");
        expectEqual("events bubble", eval(*ev, "document.getElementById('log').textContent"), "'bubbled from b'");
        expect("timers are pending", ev->nextTimer().has_value());
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        ev->runTimers();
        expectEqual("later timers run when due", eval(*ev, "fired"), "11");
        expect("the interval keeps a timer pending", ev->nextTimer() && *ev->nextTimer() > 1000);
        eval(*ev, "clearInterval(tick)");
        expect("cleared timers are gone", !ev->nextTimer());
        ev->click(1, 1, 0); // focus nothing in particular
        expectEqual("dispatchEvent from scripts", eval(*ev, "let n = 0; const t = new EventTarget(); t.addEventListener('ping', e => n += e.detail); t.dispatchEvent(new CustomEvent('ping', { detail: 5 })); n"), "5");
        expectEqual("once listeners", eval(*ev, "let c = 0; document.body.addEventListener('x', () => c++, { once: true }); document.body.dispatchEvent(new Event('x')); document.body.dispatchEvent(new Event('x')); c"), "1");
    }
    {
        auto nav = pageFrom("<p>redirecting</p><script>location.href = '/elsewhere'</script>");
        auto target = nav->takeNavigation();
        expect("JavaScript redirects are requested", target && target->url.serialize() == "https://test.example/elsewhere");
    }

    // --- Errors don't stop the page ---
    {
        auto ep = pageFrom("<p id=x>before</p><script>undefinedFunction()</script><script>document.getElementById('x').textContent = 'after'</script>");
        expectEqual("a failing script doesn't stop the next", eval(*ep, "document.getElementById('x').textContent"), "'after'");
    }
    {
        auto lp = pageFrom("<div id=t></div><script>const s = document.createElement('script'); s.textContent = \"document.getElementById('t').textContent = 'loaded'\"; document.head.appendChild(s)</script>");
        expectEqual("scripts added by scripts run", eval(*lp, "document.getElementById('t').textContent"), "'loaded'");
    }
    {
        auto lazy = pageFrom("<img id=i data-src='real.png'><script>new IntersectionObserver(es => es.forEach(e => { if (e.isIntersecting) e.target.src = e.target.dataset.src })).observe(document.getElementById('i'))</script>");
        expectEqual("IntersectionObserver lazy loading", eval(*lazy, "document.getElementById('i').getAttribute('src')"), "'real.png'");
    }
    {
        Page::setScriptingEnabled(false);
        auto off = pageFrom("<p id=x>static</p><script>document.getElementById('x').textContent = 'js'</script>");
        expect("scripting can be turned off", !off->hasScripting());
        Page::setScriptingEnabled(true);
    }

    return test::summary("script");
}
