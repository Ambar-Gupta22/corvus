#include <corvus/corvus.h>
#include <corvus/http_transport.h>

#include <iostream>
#include <memory>

int main() {
    auto llm = std::make_shared<corvus::MockLLM>();
    llm->reply("hello");
    auto agent = corvus::AgentBuilder().withModel(llm).build();
    const auto result = agent.run("hi");

    // An invalid URL fails before connecting; this only proves the transport
    // is linked in.
    corvus::HttpRequest request;
    request.url = "not a url";
    const auto response = corvus::defaultHttpTransport()->post(request, nullptr, {});

    std::cout << result.output << " / " << response.error << "\n";
    return result.output == "hello" && response.status == 0 ? 0 : 1;
}
