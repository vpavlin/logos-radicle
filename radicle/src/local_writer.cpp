#include "local_writer.h"

#include "radicle_ffi.h"

#include <nlohmann/json.hpp>

#include <utility>

namespace radicle {

namespace {

/// Take ownership of a string the Rust side allocated, copy it into a
/// `std::string`, and free the original.
///
/// Deliberately a duplicate of `local_reader.cpp`'s `take()` rather than a
/// shared helper. It is four lines, and each file owning its own means the
/// ownership rule for a boundary is visible in the file that crosses it —
/// which matters more here than the duplication costs, because getting it
/// wrong is a leak or a double-free rather than a wrong answer.
std::string take(char* owned)
{
    if (!owned)
        return nlohmann::json{{"error", "local backend returned no data"}}.dump();

    std::string out(owned);
    radicle_free_string(owned);
    return out;
}

} // namespace

LocalWriter::LocalWriter(std::string home, std::string socket)
    : m_home(std::move(home))
    , m_socket(std::move(socket))
{
}

std::string LocalWriter::canWrite()
{
    return take(radicle_local_can_write(m_home.c_str()));
}

std::string LocalWriter::commentOnIssue(const std::string& rid, const std::string& id,
                                        const std::string& body)
{
    return take(radicle_local_comment_on_issue(m_home.c_str(), m_socket.c_str(),
                                               rid.c_str(), id.c_str(), body.c_str()));
}

std::string LocalWriter::createIssue(const std::string& rid, const std::string& title,
                                     const std::string& description)
{
    return take(radicle_local_create_issue(m_home.c_str(), m_socket.c_str(),
                                           rid.c_str(), title.c_str(),
                                           description.c_str()));
}

std::string LocalWriter::publishChatAddress(const std::string& rid, const std::string& chat,
                                            int64_t nowMs)
{
    return take(radicle_local_publish_chat_address(m_home.c_str(), m_socket.c_str(),
                                                   rid.c_str(), chat.c_str(), nowMs));
}

std::string LocalWriter::recordChatGroup(const std::string& rid, const std::string& convoId,
                                         int64_t nowMs, bool replace)
{
    return take(radicle_local_record_chat_group(m_home.c_str(), m_socket.c_str(),
                                                rid.c_str(), convoId.c_str(), nowMs,
                                                replace ? 1 : 0));
}

std::string LocalWriter::acceptChatRevision(const std::string& rid,
                                            const std::string& revision, int64_t nowMs)
{
    return take(radicle_local_accept_chat_revision(m_home.c_str(), m_socket.c_str(),
                                                   rid.c_str(), revision.c_str(), nowMs));
}

} // namespace radicle
