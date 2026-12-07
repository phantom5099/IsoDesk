#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace isodesk::host {

struct ExternalSeatMirrorInfo {
    std::uint32_t owner_pid{0};
    std::uint32_t session_id{0};
    std::string sandbox_id;
    std::string agent_sid;
    std::string exchange_dir_utf8;
};

class AclLedger {
public:
    // Collects strict ancestor directories and canonical aliases so callers can record the fail-safe ledger
    // on disk BEFORE mutating any NTFS DACL (`AGENTS.md` §4 Invariant #2).
    static void CollectMountAndAncestorTargets(
        std::string_view dir_utf8,
        std::vector<std::string>& in_out_mounts,
        std::vector<std::string>& in_out_ancestors);

    static bool GrantSingleFolderTraverseToSid(std::string_view dir_utf8, std::string_view sid_utf8) noexcept;
    static void RevokeSingleFolderAccessForSid(std::string_view dir_utf8, std::string_view sid_utf8) noexcept;

    static bool GrantDirectoryAccessToSid(
        std::string_view dir_utf8,
        std::string_view sid_utf8,
        bool allow_write,
        std::vector<std::string>* out_mounted_dirs_utf8 = nullptr,
        std::vector<std::string>* out_ancestor_dirs_utf8 = nullptr) noexcept;
    static void RevokeDirectoryAccessForSid(std::string_view dir_utf8, std::string_view sid_utf8) noexcept;

    static void SpawnProcessSeatGuard() noexcept;

    static void PersistActiveSeatForFailSafe(
        std::string_view sandbox_id,
        std::string_view agent_sid,
        std::string_view exchange_dir_utf8,
        const std::vector<std::string>& mounted_dirs_utf8,
        const std::vector<std::string>& ancestor_dirs_utf8 = {},
        std::uint32_t session_id = 0) noexcept;

    static void ClearPersistedSeatFailSafe() noexcept;
    static void RecoverStaleAgentSeatOnStartup() noexcept;
    static void RemoveExchangeDirectoryCleanly(std::string_view dir_utf8) noexcept;
    [[nodiscard]] static bool QueryLiveExternalSeat(ExternalSeatMirrorInfo& out_info) noexcept;
};

} // namespace isodesk::host
