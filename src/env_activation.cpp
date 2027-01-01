#include "env.h"
#include <set>
#include <utility>

namespace setup::env {
namespace {

constexpr char JournalFile[] = "activation-pending-v1.json";
constexpr std::uint64_t MaxJournalBytes = 1024 * 1024;

struct JournalEntry {
    std::string component, destination;
    bool hadOriginal = false, restoring = false;
};

struct Journal {
    std::string transaction;
    std::vector<JournalEntry> entries;
};

fs::path JournalPath(const Layout& layout) { return layout.inventory / JournalFile; }

Json ToJson(const JournalEntry& entry) {
    return Json{{"component", entry.component}, {"destination", entry.destination},
        {"hadOriginal", entry.hadOriginal}, {"restoring", entry.restoring}};
}

Journal ReadJournal(const Layout& layout) {
    const auto path = JournalPath(layout);
    PlainPath(path);
    const auto value = Json::parse(ReadFileBytes(path, MaxJournalBytes));
    if (!value.is_object()) throw Error("", "环境恢复日志格式无效");
    Journal journal;
    const auto transaction = value.find("transaction");
    if (transaction == value.end() || !transaction->is_string()) throw Error("", "环境恢复日志格式无效");
    journal.transaction = transaction->get<std::string>();
    const auto entries = value.find("entries");
    if (entries == value.end() || !entries->is_array()) throw Error("", "环境恢复日志格式无效");
    for (const auto& item : *entries) {
        if (!item.is_object()) throw Error("", "环境恢复日志格式无效");
        JournalEntry entry;
        const auto component = item.find("component");
        const auto destination = item.find("destination");
        const auto hadOriginal = item.find("hadOriginal");
        const auto restoring = item.find("restoring");
        if (component == item.end() || !component->is_string() || destination == item.end() || !destination->is_string() ||
            hadOriginal == item.end() || !hadOriginal->is_boolean() || restoring == item.end() || !restoring->is_boolean())
            throw Error("", "环境恢复日志格式无效");
        entry.component = component->get<std::string>();
        entry.destination = destination->get<std::string>();
        entry.hadOriginal = hadOriginal->get<bool>();
        entry.restoring = restoring->get<bool>();
        journal.entries.push_back(std::move(entry));
    }
    return journal;
}

void WriteJournal(const Layout& layout, const Journal& journal) {
    Json entries = Json::array();
    for (const auto& entry : journal.entries) entries.push_back(ToJson(entry));
    WriteJson(JournalPath(layout), Json{{"transaction", journal.transaction}, {"entries", std::move(entries)}});
}

void ValidateEntries(const Layout& layout, const Journal& journal) {
    SafeSegment(journal.transaction, "transaction");
    std::set<std::string> components;
    for (const auto& entry : journal.entries) {
        const auto parts = Split(entry.destination, '/');
        if (parts.size() != 4 || parts[0] != "runtime" || parts[1] != entry.component ||
            !components.insert(entry.component).second)
            throw Error("", "无效的组件恢复目标");
        for (const auto& part : parts) SafeSegment(part, "recovery path");
        PlainPath(FromSlash(layout.root, entry.destination));
        PlainPath(layout.quarantine / journal.transaction / entry.component);
        PlainPath(layout.TransactionDir(journal.transaction) / "components" / entry.component);
    }
}

bool WithinComponent(const fs::path& destination, const fs::path& prefix) {
    const auto relative = destination.lexically_relative(prefix);
    return !relative.empty() && *relative.begin() != "..";
}

struct ActivatedComponent {
    std::optional<fs::path> backup;
};

std::optional<fs::path> MoveExistingToBackup(const Layout& layout, const std::string& transaction,
    const std::string& component, const fs::path& destination) {
    if (!PathExists(destination)) return std::nullopt;
    const auto backup = layout.quarantine / transaction / component;
    if (PathExists(backup)) RetryFile("移除组件备份", backup, [&] { RemoveAll(backup); });
    RetryFile("创建组件备份目录", backup.parent_path(), [&] { CreateDirectories(backup.parent_path()); });
    RetryFile("备份已安装组件", destination, [&] { RenamePath(destination, backup); });
    return backup;
}

void RestoreBackup(const fs::path& destination, const std::optional<fs::path>& backup) {
    if (backup && PathExists(*backup)) {
        RetryFile("恢复已安装组件", destination, [&] { RenamePath(*backup, destination); });
    }
}

ActivatedComponent ActivateComponent(const Layout& layout, const PreparedState& state, const PreparedComponent& prepared) {
    const auto component = SafeSegment(prepared.component.componentId, "component");
    const auto source = layout.TransactionDir(state.transactionId) / "components" / component;
    const auto destination = FromSlash(layout.root, prepared.component.relativePath);
    const auto parent = destination.parent_path();
    if (parent.empty()) throw Error("", "组件路径缺少父目录");
    RetryFile("创建组件父目录", parent, [&] { CreateDirectories(parent); });
    auto backup = MoveExistingToBackup(layout, state.transactionId, component, destination);
    try {
        RetryFile("激活受管组件", destination, [&] { RenamePath(source, destination); });
    } catch (const Error& error) {
        try {
            RestoreBackup(destination, backup);
        } catch (const std::exception& rollback) {
            throw Error(error.code, error.what() + std::string("；组件回滚同样失败：") + rollback.what(),
                error.retryable, error.osError);
        }
        throw;
    }
    return ActivatedComponent{std::move(backup)};
}

void CheckActivatedComponent(const Layout& layout, const PreparedComponent& prepared) {
    const auto started = prepared.staged ? "verifying" : "reuse-checking";
    const auto finished = prepared.staged ? "verified" : "reuse-checked";
    Emit(prepared.component.componentId, started, 0, 0);
    try {
        CheckComponent(layout, prepared.component, prepared.staged);
    } catch (const Error& error) {
        throw WithContext("环境组件校验失败，请运行环境修复后重试", error);
    }
    Emit(prepared.component.componentId, finished, 0, 0);
}

void ActivateAndPublish(const Layout& layout, const PreparedState& state, const EnvironmentSnapshot& snapshot,
    std::vector<ActivatedComponent>& activated) {
    for (const auto& prepared : state.components) {
        if (prepared.staged) {
            journal::Record(layout, state.transactionId, prepared);
            activated.push_back(ActivateComponent(layout, state, prepared));
        }
        CheckActivatedComponent(layout, prepared);
    }
    WriteJson(layout.inventory / "environments" / fs::u8path(snapshot.generation + ".json"), ToJson(snapshot));
    WriteJson(layout.CurrentSnapshot(), ToJson(snapshot));
    journal::MarkCommitted(layout, snapshot.generation);
}

void Cleanup(const Layout& layout, const PreparedState& state, const std::vector<ActivatedComponent>& activated) {
    for (const auto& item : activated) {
        if (!item.backup) continue;
        try {
            RemoveAll(*item.backup);
        } catch (const std::exception&) {
            // 备份回收失败不改变已提交的结果。
        }
    }
    try {
        RemoveAll(layout.TransactionDir(state.transactionId));
    } catch (const std::exception&) {
        // 暂存目录保留，等待下次清理。
    }
}

void WriteReceipts(const Layout& layout, const PreparedState& state) {
    for (const auto& prepared : state.components) {
        const auto receipt = layout.inventory / "receipts" / fs::u8path(prepared.component.componentId) /
            fs::u8path(prepared.component.artifactId + ".json");
        try {
            WriteJson(receipt, ToJson(prepared.component));
        } catch (const std::exception&) {
            // 回执只用于追溯，缺失不影响已提交环境。
        }
    }
}

}

namespace journal {

void Begin(const Layout& layout, const std::string& transaction) {
    Recover(layout, std::nullopt);
    WriteJournal(layout, Journal{transaction, {}});
}

void Record(const Layout& layout, const std::string& transaction, const PreparedComponent& prepared) {
    auto journal = ReadJournal(layout);
    if (journal.transaction != transaction) throw Error("", "环境激活日志已被其他事务接管");
    const auto destination = FromSlash(layout.root, prepared.component.relativePath);
    JournalEntry entry;
    entry.component = prepared.component.componentId;
    entry.destination = prepared.component.relativePath;
    entry.hadOriginal = PathExists(destination);
    entry.restoring = false;
    journal.entries.push_back(std::move(entry));
    ValidateEntries(layout, journal);
    WriteJournal(layout, journal);
}

void Finish(const Layout& layout) {
    const auto path = JournalPath(layout);
    if (PathExists(path)) RemoveFile(path);
}

void MarkCommitted(const Layout& layout, const std::string& transaction) {
    WriteJson(layout.inventory / "transactions" / fs::u8path(transaction + ".json"),
        Json{{"schemaVersion", 2}, {"generation", transaction}, {"state", "committed"}});
}

void Recover(const Layout& layout, const std::optional<std::string>& expected) {
    const auto path = JournalPath(layout);
    if (!PathExists(path)) return;
    auto journal = ReadJournal(layout);
    SafeSegment(journal.transaction, "transaction");
    ValidateEntries(layout, journal);
    if (expected && *expected != journal.transaction) throw Error("", "另一个环境事务持有恢复日志");
    const auto current = LoadCurrent(layout);
    if (current && current->generation == journal.transaction) {
        MarkCommitted(layout, journal.transaction);
        Finish(layout);
        return;
    }
    while (!journal.entries.empty()) {
        auto& entry = journal.entries.back();
        const auto id = SafeSegment(entry.component, "component");
        const auto destination = FromSlash(layout.root, entry.destination);
        if (!WithinComponent(destination, layout.runtime / id)) throw Error("", "环境恢复路径超出所属组件");
        const auto backup = layout.quarantine / journal.transaction / id;
        const auto source = layout.TransactionDir(journal.transaction) / "components" / id;
        if (!entry.restoring) {
            // 备份仍在或者原本没有目标目录时，才可以移走本次激活的内容。
            if ((PathExists(backup) || !entry.hadOriginal) && !PathExists(source) && PathExists(destination)) {
                CreateDirectories(source.parent_path());
                RenamePath(destination, source);
            }
            entry.restoring = true;
            WriteJournal(layout, journal);
        }
        if (PathExists(backup)) {
            CreateDirectories(destination.parent_path());
            RenamePath(backup, destination);
        }
        journal.entries.pop_back();
        WriteJournal(layout, journal);
    }
    Finish(layout);
}

}

void ActivateCommit(const Layout& layout, const PreparedState& state, const EnvironmentSnapshot& snapshot) {
    journal::Begin(layout, state.transactionId);
    std::vector<ActivatedComponent> activated;
    std::exception_ptr failure;
    try {
        ActivateAndPublish(layout, state, snapshot, activated);
    } catch (...) {
        failure = std::current_exception();
    }
    if (failure) {
        try {
            journal::Recover(layout, state.transactionId);
        } catch (const std::exception& rollback) {
            throw Error("", std::string("环境回滚失败，已保留恢复日志：") + rollback.what());
        }
        std::rethrow_exception(failure);
    }
    journal::Finish(layout);
    Cleanup(layout, state, activated);
    const auto retired = layout.runtime / "open-computer-use";
    if (IsDirectory(retired)) {
        try {
            RemoveAll(retired);
        } catch (const std::exception&) {
            // 已退役组件清理失败不影响本次提交。
        }
    }
    WriteReceipts(layout, state);
}

}
