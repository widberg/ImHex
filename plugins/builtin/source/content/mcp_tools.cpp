#include <content/providers/file_provider.hpp>
#include <hex/api/content_registry/communication_interface.hpp>
#include <hex/api/imhex_api/provider.hpp>
#include <hex/api/task_manager.hpp>
#include <hex/helpers/crypto.hpp>
#include <romfs/romfs.hpp>
#include <wolv/literals.hpp>

#include <algorithm>
#include <chrono>
#include <future>
#include <memory>
#include <stdexcept>
#include <thread>

namespace hex::plugin::builtin {

    using namespace wolv::literals;

    namespace {

        // MCP tool callbacks run on a background socket-server worker thread, but several
        // of them touch GUI-owned state (the provider list, providers, events) that may
        // only be accessed from the main thread. Run the given function on the main thread
        // and block the worker until it produces its result.
        template<typename Func>
        auto runOnMainThread(Func &&func) {
            using Result = decltype(func());

            std::promise<Result> promise;
            auto future = promise.get_future();

            TaskManager::doLater([&] {
                try {
                    promise.set_value(func());
                } catch (...) {
                    promise.set_exception(std::current_exception());
                }
            });

            return future.get();
        }

    }

    void registerMCPTools() {
        ContentRegistry::MCP::registerTool(romfs::get("mcp/tools/open_file.json").string(), [](const nlohmann::json &data) -> nlohmann::json {
            auto filePath = data.at("file_path").get<std::string>();

            // Create and open the provider on the main thread (the provider list is GUI-owned).
            auto provider = runOnMainThread([&]() -> std::shared_ptr<prv::Provider> {
                auto provider = ImHexApi::Provider::createProvider("hex.builtin.provider.file", true);
                auto *fileProvider = dynamic_cast<FileProvider*>(provider.get());
                if (fileProvider == nullptr)
                    return nullptr;

                fileProvider->setPath(filePath);
                ImHexApi::Provider::openProvider(provider);

                return provider;
            });

            if (provider == nullptr)
                throw std::runtime_error("Failed to create file provider.");

            // openProvider opens the file asynchronously and removes the provider again on
            // failure, so wait until it either becomes available or is removed.
            using namespace std::chrono_literals;
            const auto deadline = std::chrono::steady_clock::now() + 30s;
            while (true) {
                auto status = runOnMainThread([&]() -> int {
                    if (provider->isAvailable())
                        return 1;   // opened successfully

                    const auto providers = ImHexApi::Provider::getProviders();
                    if (std::ranges::find(providers, provider.get()) == providers.end())
                        return -1;  // open failed and the provider was removed

                    return 0;       // still opening
                });

                if (status == 1)
                    break;
                if (status == -1 || std::chrono::steady_clock::now() >= deadline)
                    throw std::runtime_error("Failed to open file '" + filePath + "'.");

                std::this_thread::sleep_for(50ms);
            }

            auto result = runOnMainThread([&]() -> nlohmann::json {
                return nlohmann::json {
                    { "handle", provider->getID() },
                    { "name", provider->getName() },
                    { "type", provider->getTypeName().get() },
                    { "size", provider->getSize() },
                    { "is_writable", provider->isWritable() }
                };
            });

            return mcp::StructuredContent {
                .text = result.dump(),
                .data = result
            };
        });

        ContentRegistry::MCP::registerTool(romfs::get("mcp/tools/list_open_data_sources.json").string(), [](const nlohmann::json &) -> nlohmann::json {
            return runOnMainThread([&]() -> nlohmann::json {
                const auto &providers = ImHexApi::Provider::getProviders();
                nlohmann::json array = nlohmann::json::array();
                for (const auto &provider : providers) {
                    nlohmann::json providerInfo;
                    providerInfo["name"] = provider->getName();
                    providerInfo["type"] = provider->getTypeName().get();
                    providerInfo["size"] = provider->getSize();
                    providerInfo["is_writable"] = provider->isWritable();
                    providerInfo["handle"] = provider->getID();

                    array.push_back(providerInfo);
                }

                nlohmann::json result;
                result["data_sources"] = array;

                return mcp::StructuredContent {
                    .text = result.dump(),
                    .data = result
                };
            });
        });

        ContentRegistry::MCP::registerTool(romfs::get("mcp/tools/select_data_source.json").string(), [](const nlohmann::json &data) -> nlohmann::json {
            return runOnMainThread([&]() -> nlohmann::json {
                const auto &providers = ImHexApi::Provider::getProviders();
                auto handle = data.at("handle").get<u64>();

                for (size_t i = 0; i < providers.size(); i++) {
                    if (providers[i]->getID() == handle) {
                        ImHexApi::Provider::setCurrentProvider(static_cast<i64>(i));
                        break;
                    }
                }

                auto *currentProvider = ImHexApi::Provider::get();
                if (currentProvider == nullptr)
                    throw std::runtime_error("No data source is currently open.");

                nlohmann::json result = {
                    { "selected_handle", currentProvider->getID() }
                };
                return mcp::StructuredContent {
                    .text = result.dump(),
                    .data = result
                };
            });
        });

        ContentRegistry::MCP::registerTool(romfs::get("mcp/tools/read_data.json").string(), [](const nlohmann::json &data) -> nlohmann::json {
            return runOnMainThread([&]() -> nlohmann::json {
                auto address = data.at("address").get<u64>();
                auto size = data.at("size").get<u64>();

                auto provider = ImHexApi::Provider::get();
                if (provider == nullptr)
                    throw std::runtime_error("No data source is currently open. Open a file first.");

                const auto actualSize = provider->getActualSize();

                // Clamp the requested range to the data source, guarding against an address
                // past the end (which would underflow actualSize - address).
                size = std::min<u64>(size, 16_MiB);
                if (address < actualSize)
                    size = std::min<u64>(size, actualSize - address);
                else
                    size = 0;

                std::vector<u8> buffer(size);
                provider->read(address, buffer.data(), buffer.size());

                auto base64 = crypt::encode64(buffer);

                nlohmann::json result = {
                    { "handle", provider->getID() },
                    { "data", std::string(base64.begin(), base64.end()) },
                    { "data_size", buffer.size() }
                };
                return mcp::StructuredContent {
                    .text = result.dump(),
                    .data = result
                };
            });
        });
    }

}
