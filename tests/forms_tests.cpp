// Forms: clicking, typing, keys, focus, and the requests submissions make.

#include <string>

#include "Test.h"
#include "talon/Page.h"

using namespace talon;
using test::expect;
using test::expectEqual;
namespace talon {
// So failed checks can print which effect they got.
std::ostream& operator<<(std::ostream& out, Page::FormEffect effect)
{
    static const char* names[] = { "None", "Changed", "Submit", "OpenSelect" };
    return out << names[static_cast<int>(effect)];
}
} // namespace talon

using Effect = Page::FormEffect;
using Key = Page::EditKey;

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
    response.url = *net::URL::parse("https://test.example/dir/page.html");
    response.status = 200;
    response.headers.add("Content-Type", "text/html");
    response.body = "<!doctype html><body style='margin:0'>" + html;
    return Page::fromResponse(std::move(response), fonts, { 800, 600 }, Page::Subresources::None);
}

Page::Interaction clickOn(Page& page, std::string_view id)
{
    const dom::Element* e = page.elementById(id);
    auto rect = e ? page.elementRect(*e) : std::nullopt;
    if (!rect)
        return {};
    return page.click(rect->x + rect->width / 2, rect->y + rect->height / 2);
}

std::string submitted(const Page::Interaction& i)
{
    if (i.effect != Effect::Submit || !i.request)
        return "<no submit>";
    return i.request->method + " " + i.request->url.serialize() + (i.request->body.empty() ? "" : " " + i.request->body);
}

bool paints(const Page& page, std::string_view text)
{
    for (const auto& item : page.displayList().items) {
        if (item.kind == paint::DisplayItem::Kind::Text && item.text == text)
            return true;
    }
    return false;
}

const char* kForm = R"(<form id=f action=/search>
<input id=q name=q value=old>
<input id=pw type=password name=pw placeholder="Password">
<input id=cb type=checkbox name=remember>
<input id=r1 type=radio name=size value=s checked><input id=r2 type=radio name=size value=l>
<select id=sel name=color><option value=r>Red<option selected>Green<option value=b>Blue</select>
<textarea id=ta name=note>hi</textarea>
<input type=hidden name=token value=t0k>
<input name=off disabled value=x>
<label id=lab for=cb>Remember me</label>
<button id=go name=action value=find>Go</button>
<input id=rs type=reset>
</form>)";

} // namespace

int main()
{
    // --- Typing ---
    {
        auto page = pageFrom(kForm);
        expectEqual("click a text field focuses it", clickOn(*page, "q").effect, Effect::Changed);
        expect("focused", page->focusedControl() == page->elementById("q") && page->focusedControlTakesText());
        page->typeText("er");
        expect("typed at the end", paints(*page, "older"));
        page->editKey(Key::Backspace);
        page->editKey(Key::Home);
        page->typeText("x");
        page->editKey(Key::End);
        page->editKey(Key::Left);
        page->editKey(Key::Delete);
        expect("editing keys", paints(*page, "xold"));
        page->typeText("é"); // UTF-8
        page->editKey(Key::Backspace);
        expect("backspace removes a whole character", paints(*page, "xold"));
    }

    // --- Submitting: every kind of control ---
    {
        auto page = pageFrom(kForm);
        clickOn(*page, "cb");
        clickOn(*page, "r2");
        page->chooseOption(*page->elementById("sel"), 2);
        clickOn(*page, "ta");
        page->editKey(Key::Enter);
        page->typeText("ok");
        auto result = clickOn(*page, "go");
        expectEqual("GET submission",
                    submitted(result),
                    "GET https://test.example/search?q=old&pw=&remember=on&size=l&color=b&note=hi%0D%0Aok&token=t0k&action=find");
        expect("Referer is sent", result.request && result.request->headers.get("Referer"));
    }
    {
        auto page = pageFrom(kForm);
        expectEqual("defaults: checked radio, selected option without a value",
                    submitted(page->editKey(Key::Enter).effect == Effect::None ? clickOn(*page, "go") : Page::Interaction {}),
                    "GET https://test.example/search?q=old&pw=&size=s&color=Green&note=hi&token=t0k&action=find");
    }
    {
        auto page = pageFrom(kForm);
        clickOn(*page, "q");
        page->typeText(" & more");
        expectEqual("Enter submits with the first submit button",
                    submitted(page->editKey(Key::Enter)),
                    "GET https://test.example/search?q=old+%26+more&pw=&size=s&color=Green&note=hi&token=t0k&action=find");
    }
    {
        auto page = pageFrom("<form action='login' method=POST><input name=user value='ann b'><input type=submit id=s></form>");
        auto result = clickOn(*page, "s");
        expectEqual("POST submission", submitted(result), "POST https://test.example/dir/login user=ann+b");
        expect("form content type", result.request && result.request->headers.get("Content-Type")
                                        && *result.request->headers.get("Content-Type") == "application/x-www-form-urlencoded");
        expect("Origin is sent", result.request && result.request->headers.get("Origin")
                                     && *result.request->headers.get("Origin") == "https://test.example");
    }
    {
        auto page = pageFrom("<form method=post enctype=multipart/form-data><input name=a value=1><button id=b>Go</button></form>");
        auto result = clickOn(*page, "b");
        expect("multipart body", result.request && result.request->body.find("Content-Disposition: form-data; name=\"a\"\r\n\r\n1\r\n") != std::string::npos);
    }
    {
        auto page = pageFrom("<form action=/a target=_blank><input name=x value=1><button id=b formaction=/b>Go</button></form>");
        auto result = clickOn(*page, "b");
        expectEqual("formaction overrides action", submitted(result), "GET https://test.example/b?x=1");
        expect("target=_blank opens a new tab", result.newTab);
    }
    {
        auto page = pageFrom("<form><input name=a id=a><input name=b></form>");
        clickOn(*page, "a");
        expectEqual("no button + two fields: Enter doesn't submit", page->editKey(Key::Enter).effect, Effect::None);
    }
    {
        auto page = pageFrom("<form action=/s><input name=only id=a></form>");
        clickOn(*page, "a");
        expectEqual("no button + one field: Enter submits", submitted(page->editKey(Key::Enter)), "GET https://test.example/s?only=");
    }

    // --- Checkboxes, radios, labels, reset ---
    {
        auto page = pageFrom(kForm);
        clickOn(*page, "lab");
        clickOn(*page, "r2");
        page->chooseOption(*page->elementById("sel"), 0);
        clickOn(*page, "q");
        page->typeText("zzz");
        clickOn(*page, "rs");
        expectEqual("reset restores defaults",
                    submitted(clickOn(*page, "go")),
                    "GET https://test.example/search?q=old&pw=&size=s&color=Green&note=hi&token=t0k&action=find");
    }
    {
        auto page = pageFrom(kForm);
        clickOn(*page, "lab");
        auto result = clickOn(*page, "go");
        expect("clicking the label checks the box", result.request && result.request->url.serialize().find("remember=on") != std::string::npos);
        clickOn(*page, "cb");
        result = clickOn(*page, "go");
        expect("clicking again unchecks", result.request && result.request->url.serialize().find("remember") == std::string::npos);
    }
    {
        auto page = pageFrom("<label><input type=checkbox id=c name=c> wrapped</label><form id=f></form>");
        auto result = page->click(30, 10);
        expectEqual("label wrapping its control", result.effect, Effect::Changed);
    }

    // --- Select, focus, painting ---
    {
        auto page = pageFrom(kForm);
        auto result = clickOn(*page, "sel");
        expectEqual("clicking a select opens it", result.effect, Effect::OpenSelect);
        expect("which select", result.select == page->elementById("sel"));
        auto options = page->selectOptions(*result.select);
        expectEqual("its options", options.size() == 3 ? options[0] + "," + options[1] + "," + options[2] : std::string("?"), "Red,Green,Blue");
        expectEqual("selected index", page->selectedIndex(*result.select), 1);
        page->editKey(Key::Down);
        expectEqual("arrow keys change the selection", page->selectedIndex(*result.select), 2);
        expect("the select shows the chosen option", paints(*page, "Blue"));
    }
    {
        auto page = pageFrom(kForm);
        expect("placeholder painted when empty", paints(*page, "Password"));
        clickOn(*page, "pw");
        page->typeText("abcd");
        expect("passwords are masked", paints(*page, "****") && !paints(*page, "abcd"));
        expect("buttons show their label", paints(*page, "Go") && paints(*page, "Reset"));
        expect("textarea shows its text", paints(*page, "hi"));
    }
    {
        auto page = pageFrom(kForm);
        expect("Tab focuses the first control", page->focusNextControl(true) && page->focusedControl() == page->elementById("q"));
        page->focusNextControl(true);
        expect("Tab moves on", page->focusedControl() == page->elementById("pw"));
        page->focusNextControl(false);
        page->focusNextControl(false);
        expect("Shift+Tab wraps around", page->focusedControl() == page->elementById("rs"));
        expectEqual("clicking elsewhere blurs", page->click(700, 500).effect, Effect::Changed);
        expect("nothing focused", page->focusedControl() == nullptr);
    }
    {
        auto page = pageFrom("<input id=m maxlength=3>");
        clickOn(*page, "m");
        page->typeText("abcdef");
        expect("maxlength", paints(*page, "abc") && !paints(*page, "abcd"));
        expect("disabled controls ignore clicks", pageFrom("<input id=d disabled>")->click(10, 10).effect == Effect::None);
    }

    return test::summary("forms");
}
