#include <algorithm>
#include <charconv>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "focus_utils.hh"
#include "json_logger.hh"

namespace C
{
#include <git2.h>
#ifdef __linux__
#include <libnotify/notify.h>
#endif
}

#if defined __APPLE__
#define HOST_ICON ""
#elif defined __linux__
#define HOST_ICON ""
#elif defined _WIN32
#define HOST_ICON ""
#else
#error "unknown OS"
#endif

#if defined BASH
#define BEGIN_INVISIBLE "\x01"
#define END_INVISIBLE "\x02"
#define USER "\\u"
#define HOST "\\h"
#define DIRECTORY "\\w"
#define SHORT_DIRECTORY "\\W"
#elif defined ZSH
#define BEGIN_INVISIBLE "%\x7B"
#define END_INVISIBLE "%\x7D"
#define USER "%n"
#define HOST "%m"
#define DIRECTORY "%~"
#define SHORT_DIRECTORY "%1~"
#else
#error "unknown shell"
#endif

#define COMMAND_ICON ""
#define SUCCESS_ICON ""
#define FAILURE_ICON ""
#define WAITING_ICON "󰞌"
#define PROMPT_SYMBOL COMMAND_ICON
#define LAST_COMMAND_TRUNCATION " ... "
#define ESCAPE "\x1B"
#define LEFT_SQUARE_BRACKET "\x5B"
#define BACKSLASH "\x5C"
#define RIGHT_SQUARE_BRACKET "\x5D"

#define ESCAPE_CODE_RAW(id) ESCAPE LEFT_SQUARE_BRACKET id "m"
#define ESCAPE_CODE_RAW_RESET ESCAPE_CODE_RAW("")

#define ESCAPE_CODE_COMMAND_SUCCESS ESCAPE_CODE_RAW("32")
#define ESCAPE_CODE_COMMAND_FAILURE ESCAPE_CODE_RAW("31")

#define ESCAPE_CODE_COOKED(id) BEGIN_INVISIBLE ESCAPE_CODE_RAW(id) END_INVISIBLE
#define ESCAPE_CODE_COOKED_RESET ESCAPE_CODE_COOKED("")

// clang-format off
#define ESCAPE_CODE_HOST                ESCAPE_CODE_COOKED("1;3;93")
#define ESCAPE_CODE_DIRECTORY           ESCAPE_CODE_COOKED("1;96")
#define ESCAPE_CODE_VIRTUAL_ENVIRONMENT ESCAPE_CODE_COOKED("94")
#define ESCAPE_CODE_GIT_STAGED          ESCAPE_CODE_COOKED("92")
#define ESCAPE_CODE_GIT_UNAVAILABLE     ESCAPE_CODE_COOKED("90")
#define ESCAPE_CODE_GIT_UNTRACKED       ESCAPE_CODE_COOKED("91")
#define ESCAPE_CODE_GIT_DIRTY           ESCAPE_CODE_COOKED("93")
#define ESCAPE_CODE_GIT_AHEAD_BEHIND    ESCAPE_CODE_COOKED("2;37")
#define ESCAPE_CODE_GIT_DESCRIPTION     ESCAPE_CODE_COOKED("32")
#define ESCAPE_CODE_GIT_DETACHED        ESCAPE_CODE_COOKED("31")

// clang-format on

static JSONLogger logger;

/**
 * Try to convert a string to an integer.
 *
 * @param view String to parse.
 * @param otherwise Fallback integer to return if parsing fails.
 *
 * @return The parsed integer or the fallback.
 */
template <typename T> T try_parse_number(std::string_view view, T otherwise)
{
    T result = otherwise;
    std::from_chars(view.data(), view.data() + view.size(), result);
    return result;
}

/**
 * Represent an amount of time.
 */
class Interval
{
private:
    unsigned hours;
    unsigned minutes;
    unsigned seconds;
    unsigned milliseconds;

public:
    Interval(double);
    void print_short(std::ostream&) const;
    void print_long(std::ostream&) const;
};

/**
 * Initialise from the given amount of time.
 *
 * @param delay Time measured in seconds.
 */
Interval::Interval(double delay)
{
    long long unsigned remaining = delay * 1000;
    this->milliseconds = remaining % 1000;
    this->seconds = (remaining /= 1000) % 60;
    this->minutes = (remaining /= 60) % 60;
    this->hours = remaining / 60;
    LOG_DEBUG(
        logger, "Calculated delay",
        {
            { "hours", this->hours },
            { "minutes", this->minutes },
            { "seconds", this->seconds },
            { "milliseconds", this->milliseconds },
        }
    );
}

/**
 * Output the amount of time succinctly.
 *
 * @param ostream Output stream.
 */
void Interval::print_short(std::ostream& ostream) const
{
    char fill_character = ostream.fill('0');
    if (this->hours > 0)
    {
        ostream << this->hours << ':';
    }
    ostream << std::setw(2) << this->minutes << ':';
    ostream << std::setw(2) << this->seconds << '.';
    ostream << std::setw(3) << this->milliseconds;
    ostream.fill(fill_character);
}

/**
 * Output the amount of time with units.
 *
 * @param ostream Output stream.
 */
void Interval::print_long(std::ostream& ostream) const
{
    if (this->hours > 0)
    {
        ostream << this->hours << " h ";
    }
    if (this->hours > 0 || this->minutes > 0)
    {
        ostream << this->minutes << " m ";
    }
    ostream << this->seconds << " s " << this->milliseconds << " ms";
}

/**
 * Store information about the current Git repository.
 */
class GitRepository
{
private:
    C::git_repository* repo;
    bool bare, detached;
    std::filesystem::path gitdir;
    C::git_reference* ref;
    C::git_oid const* oid;
    std::string description, tag;
    std::string state;
    unsigned dirty, staged, untracked;
    std::size_t ahead, behind;

public:
    GitRepository(void);
    std::string get_head_information(void);
    std::string get_dirty_staged_untracked_information(void);

private:
    void establish_description(void);
    void establish_tag(void);
    void establish_state(void);
    void establish_state_rebasing(void);
    void establish_dirty_staged_untracked(void);
    void establish_ahead_behind(void);
    // These are static methods because otherwise, their signatures do not
    // match the required signatures for use as callback functions.
    static int update_tag(char const*, C::git_oid*, void*);
    static int update_dirty_staged_untracked(char const*, unsigned, void*);
};

/**
 * Read the current Git repository.
 */
GitRepository::GitRepository(void) :
    repo(nullptr), bare(false), detached(false), ref(nullptr), oid(nullptr), dirty(UINT_MAX), staged(UINT_MAX),
    untracked(UINT_MAX), ahead(SIZE_MAX), behind(SIZE_MAX)
{
    if (C::git_libgit2_init() <= 0)
    {
        return;
    }
    if (C::git_repository_open_ext(&this->repo, ".", 0, nullptr) != 0)
    {
        return;
    }
    this->bare = C::git_repository_is_bare(this->repo);
    this->detached = C::git_repository_head_detached(this->repo);
    this->gitdir = C::git_repository_path(this->repo);
    this->establish_description();
    this->establish_tag();
    this->establish_state();
    this->establish_ahead_behind();
}

/**
 * Obtain a human-readable description of the working tree of the current Git
 * repository. This shall be the name of the current branch if it is available.
 * Otherwise, it shall be the hash of the most recent commit.
 */
void GitRepository::establish_description(void)
{
    if (C::git_repository_head(&this->ref, this->repo) == 0)
    {
        // According to the documentation, this retrieves the reference object
        // ID only if the reference is direct. However, I observed that it does
        // so even if the reference is symbolic (i.e. if we are on a branch).
        // There is no harm in leaving it here because if it fails, it will
        // just return a null pointer.
        this->oid = C::git_reference_target(this->ref);

        char const* branch_name;
        if (C::git_branch_name(&branch_name, this->ref) == 0)
        {
            this->description = branch_name;
            return;
        };

        // We are not on a branch. The reference must be direct. Use the commit
        // hash.
        this->description = C::git_oid_tostr_s(this->oid);
        this->description.erase(12);
        return;
    }

    // We must be on a branch with no commits. Obtain the required information
    // manually.
    std::ifstream head_file(this->gitdir / "HEAD");
    if (!head_file.good())
    {
        return;
    }
    std::getline(head_file, this->description);
    if (this->description.rfind("ref: refs/heads/", 0) == 0)
    {
        this->description.erase(0, 16);
    }
}

/**
 * Obtain the tag of the working tree of the current Git repository (if there
 * is one).
 */
void GitRepository::establish_tag(void)
{
    // If a tag or a tagged commit is not checked out (which is the case if we
    // are on a branch), don't search. (This makes the common case fast.) If
    // the most recent commit is not available, there is nothing to search
    // anyway.
    if (!this->detached || this->oid == nullptr)
    {
        return;
    }
    C::git_tag_foreach(this->repo, this->update_tag, this);
}

/**
 * Obtain the state of the working tree of the current Git repository. This
 * shall be the name of the operation currently in progress (if any).
 */
void GitRepository::establish_state(void)
{
    switch (C::git_repository_state(this->repo))
    {
    case C::GIT_REPOSITORY_STATE_BISECT:
        this->state = "bisecting";
        break;
    case C::GIT_REPOSITORY_STATE_CHERRYPICK:
    case C::GIT_REPOSITORY_STATE_CHERRYPICK_SEQUENCE:
        this->state = "cherry-picking";
        break;
    case C::GIT_REPOSITORY_STATE_MERGE:
        this->state = "merging";
        break;
    case C::GIT_REPOSITORY_STATE_REBASE:
    case C::GIT_REPOSITORY_STATE_REBASE_INTERACTIVE:
    case C::GIT_REPOSITORY_STATE_REBASE_MERGE:
        this->establish_state_rebasing();
        break;
    case C::GIT_REPOSITORY_STATE_REVERT:
    case C::GIT_REPOSITORY_STATE_REVERT_SEQUENCE:
        this->state = "reverting";
        break;
    }
}

/**
 * Obtain the rebase state of the working tree of the current Git repository.
 */
void GitRepository::establish_state_rebasing(void)
{
    this->state = "rebasing";
    std::ifstream msgnum_file(this->gitdir / "rebase-merge/msgnum");
    if (!msgnum_file.good())
    {
        return;
    }
    std::ifstream end_file(this->gitdir / "rebase-merge/end");
    if (!end_file.good())
    {
        return;
    }
    std::string msgnum_contents, end_contents;
    if (!(msgnum_file >> msgnum_contents) || !(end_file >> end_contents))
    {
        return;
    }
    this->state += ' ' + msgnum_contents + '/' + end_contents;
}

/**
 * Obtain the statuses of the index and working tree of the current Git
 * repository.
 */
void GitRepository::establish_dirty_staged_untracked(void)
{
    C::git_status_options opts = GIT_STATUS_OPTIONS_INIT;
    opts.flags = C::GIT_STATUS_OPT_INCLUDE_UNTRACKED | C::GIT_STATUS_OPT_EXCLUDE_SUBMODULES;
    C::git_status_foreach_ext(this->repo, &opts, this->update_dirty_staged_untracked, this);
}

/**
 * Check whether the given tag matches the reference of the given
 * `GitRepository` instance. If it does, update the corresponding member of the
 * latter.
 *
 * @param name Tag name.
 * @param oid Tag object ID.
 * @param self_ `GitRepository` instance whose member should be updated.
 *
 * @return 1 if the tag matches the reference, 0 otherwise.
 */
int GitRepository::update_tag(char const* name, C::git_oid* oid, void* self_)
{
    GitRepository* self = static_cast<GitRepository*>(self_);

    // Compare the object ID of the tag with the object ID of the reference.
    if (C::git_oid_cmp(oid, self->oid) != 0)
    {
        C::git_tag* tag;
        if (C::git_tag_lookup(&tag, self->repo, oid) != 0)
        {
            // This is an unannotated tag, meaning that its object ID is the
            // same as the object ID of the corresponding commit. The latter
            // does not match the object ID of the reference.
            return 0;
        }

        // This is an annotated tag, meaning that its object ID is different
        // from the object ID of the corresponding commit. Find the latter and
        // compare it with the object ID of the reference.
        C::git_oid const* oid = C::git_tag_target_id(tag);
        if (C::git_oid_cmp(oid, self->oid) != 0)
        {
            // The latter does not match the object ID of the reference.
            return 0;
        }
    }

    self->tag = name;
    if (self->tag.rfind("refs/tags/", 0) == 0)
    {
        self->tag.erase(0, 10);
    }
    // Found a match. Stop iterating.
    return 1;
}

/**
 * Check whether the given file is modified, staged or untracked. If it is,
 * update the corresponding members of the given `GitRepository` instance.
 *
 * @param path File path.
 * @param status_flags Flags indicating the status of the file.
 * @param self_ `GitRepository` instance whose members should be updated.
 *
 * @return 0.
 */
int GitRepository::update_dirty_staged_untracked(char const* path, unsigned status_flags, void* self_)
{
    GitRepository* self = static_cast<GitRepository*>(self_);
    if (status_flags
        & (C::GIT_STATUS_WT_DELETED | C::GIT_STATUS_WT_MODIFIED | C::GIT_STATUS_WT_RENAMED
           | C::GIT_STATUS_WT_TYPECHANGE))
    {
        LOG_DEBUG(logger, "Found file in repository", { { "path", path }, { "status", "dirty" } });
        ++self->dirty;
    }
    if (status_flags
        & (C::GIT_STATUS_INDEX_DELETED | C::GIT_STATUS_INDEX_MODIFIED | C::GIT_STATUS_INDEX_NEW
           | C::GIT_STATUS_INDEX_RENAMED | C::GIT_STATUS_INDEX_TYPECHANGE))
    {
        LOG_DEBUG(logger, "Found file in repository", { { "path", path }, { "status", "staged" } });
        ++self->staged;
    }
    if (status_flags & C::GIT_STATUS_WT_NEW)
    {
        LOG_DEBUG(logger, "Found file in repository", { { "path", path }, { "status", "untracked" } });
        ++self->untracked;
    }
    return 0;
}

/**
 * Obtain the number of commits the current branch and the tracked branch
 * differ by.
 */
void GitRepository::establish_ahead_behind(void)
{
    if (this->oid == nullptr)
    {
        return;
    }
    C::git_reference* upstream_ref;
    if (C::git_branch_upstream(&upstream_ref, this->ref) != 0)
    {
        return;
    }
    // As mentioned previously, though the documentation says this doesn't work
    // on symbolic references, I have observed that it does. Still, guard
    // against the possibility that it doesn't.
    C::git_oid const* upstream_oid = git_reference_target(upstream_ref);
    if (upstream_oid == nullptr)
    {
        return;
    }
    C::git_graph_ahead_behind(&this->ahead, &this->behind, this->repo, this->oid, upstream_oid);
}

/**
 * Provide information about the checkout type, branch or commit ID and tag,
 * deviation from the remote repository and the in-progress operation of the
 * current Git repository in a manner suitable to display in the shell prompt.
 *
 * @return Git information.
 */
std::string GitRepository::get_head_information(void)
{
    if (this->repo == nullptr)
    {
        return "";
    }
    std::ostringstream information_stream;
    if (this->bare)
    {
        information_stream << "bare | ";
    }
    if (this->detached)
    {
        information_stream << ESCAPE_CODE_GIT_DETACHED << this->description << ESCAPE_CODE_COOKED_RESET;
    }
    else
    {
        information_stream << ESCAPE_CODE_GIT_DESCRIPTION << this->description << ESCAPE_CODE_COOKED_RESET;
    }
    if (!this->tag.empty())
    {
        information_stream << " 󰓼 " << this->tag;
    }
    if (this->ahead != SIZE_MAX && this->behind != SIZE_MAX)
    {
        information_stream << " " ESCAPE_CODE_GIT_AHEAD_BEHIND " +" << this->ahead << ",−" << this->behind
                           << ESCAPE_CODE_COOKED_RESET;
    }
    if (!this->state.empty())
    {
        information_stream << " | " << this->state;
    }
    return information_stream.str();
}

/**
 * Provide information about the changes in the current Git repository in a
 * manner suitable to display in the shell prompt.
 *
 * @return Git information.
 */
std::string GitRepository::get_dirty_staged_untracked_information(void)
{
    if (this->repo == nullptr)
    {
        return "";
    }
    // Executed lazily instead of in the constructor because it may take a long
    // time.
    if (this->dirty == UINT_MAX || this->staged == UINT_MAX || this->untracked == UINT_MAX)
    {
        this->dirty = this->staged = this->untracked = 0;
        this->establish_dirty_staged_untracked();
    }
    std::ostringstream information_stream;
    if (this->dirty > 0)
    {
        information_stream << " " ESCAPE_CODE_GIT_DIRTY " " << this->dirty << ESCAPE_CODE_COOKED_RESET;
    }
    if (this->staged > 0)
    {
        information_stream << " " ESCAPE_CODE_GIT_STAGED " " << this->staged << ESCAPE_CODE_COOKED_RESET;
    }
    if (this->untracked > 0)
    {
        information_stream << " " ESCAPE_CODE_GIT_UNTRACKED " " << this->untracked << ESCAPE_CODE_COOKED_RESET;
    }
    return information_stream.str();
}

/**
 * Show a completed command using a desktop notification.
 *
 * @param last_command Most-recently run command.
 * @param exit_code Code with which the command exited.
 * @param interval Running time of the command.
 */
void notify_desktop(std::string_view const& last_command, int exit_code, Interval const& interval)
{
    std::ostringstream description_stream;
    description_stream << "exit " << exit_code << " in ";
    interval.print_long(description_stream);
    std::string description = description_stream.str();
    LOG_DEBUG(logger, "Sending notification", { { "title", last_command }, { "subtitle", description } });
#if defined __APPLE__ || defined _WIN32
    // Use OSC 777, which is supported on Kitty and Wezterm, the terminals I
    // use on these systems respectively.
    std::clog << ESCAPE RIGHT_SQUARE_BRACKET "777;notify;" << last_command << ';' << description << ESCAPE BACKSLASH;
#else
    // Xfce Terminal (the best terminal) does not support OSC 777. Do it the
    // hard way.
    C::notify_init("Terminal");
    C::NotifyNotification* notif = C::notify_notification_new(
        last_command.data(), description.data(), exit_code == 0 ? "dialog-information" : "dialog-error"
    );
    C::notify_notification_show(notif, nullptr);
    // C::notify_uninit();
#endif
}

/**
 * Show a completed command textually.
 *
 * @param last_command Most-recently run command.
 * @param exit_code Code with which the command exited.
 * @param interval Running time of the command.
 * @param columns Width of the terminal window.
 */
void write_report(std::string_view const& last_command, int exit_code, Interval const& interval, std::size_t columns)
{
    // Reserve some blank space to the left of the report and some space for
    // the additional text in the report other than the command.
    std::size_t left_reserved_len = 10;
    std::size_t extra_reserved_len = 30;
    // If the command were to be truncated in the middle, what is the shortest
    // it could become?
    std::size_t last_command_truncation_len = sizeof LAST_COMMAND_TRUNCATION - 1;
    std::size_t last_command_truncated_min_len = 2 + last_command_truncation_len;
    std::size_t last_command_available_len
        = columns <= left_reserved_len + extra_reserved_len + last_command_truncated_min_len
        ? last_command_truncated_min_len
        : columns - left_reserved_len - extra_reserved_len;
    std::ostringstream report_stream;
    if (last_command.size() <= last_command_available_len)
    {
        report_stream << COMMAND_ICON " " << last_command;
    }
    else
    {
        std::size_t left_piece_len = (last_command_available_len - last_command_truncation_len) / 2;
        std::size_t right_piece_len = left_piece_len;
        LOG_DEBUG(
            logger, "Breaking command into pieces",
            { { "left_piece_len", left_piece_len }, { "right_piece_len", right_piece_len } }
        );
        report_stream << COMMAND_ICON " " << last_command.substr(0, left_piece_len);
        report_stream << " ... " << last_command.substr(last_command.size() - right_piece_len);
    }
    if (exit_code == 0)
    {
        report_stream << " " ESCAPE_CODE_COMMAND_SUCCESS SUCCESS_ICON ESCAPE_CODE_RAW_RESET " ";
    }
    else
    {
        report_stream << " " ESCAPE_CODE_COMMAND_FAILURE FAILURE_ICON ESCAPE_CODE_RAW_RESET " ";
    }
    std::time_t ts = std::time(nullptr);
    report_stream << std::put_time(std::localtime(&ts), "%T " WAITING_ICON " ");
    interval.print_short(report_stream);

    // Determine the number of UTF-8 code points in the report. The C++
    // standard does not specify a UTF-8 encoding (or any encoding for that
    // matter) for all characters, but the ones for which it does are enough,
    // because the characters in the report are either those or Nerd Font
    // characters (which have specific code points), or are received as input
    // (whence their encoding doesn't matter, since they will just be output
    // without processing). Consequently, counting like this should result in
    // correct output in a UTF-8 terminal.
    std::string report = report_stream.str();
    std::size_t report_size = std::count_if(
        report.cbegin(), report.cend(),
        [](char const& report_char)
        {
            return (report_char & 0xC0) != 0x80;
        }
    );
    LOG_DEBUG(logger, "Constructed report", { { "bytes", report.size() }, { "code_points", report_size } });

    // Ensure that the text is right-aligned. Compensate for multi-byte
    // characters and non-printing sequences.
    std::size_t multi_byte_correction = report.size() - report_size;
    std::size_t constexpr non_printing_correction
        = (sizeof ESCAPE_CODE_COMMAND_SUCCESS + sizeof ESCAPE_CODE_RAW_RESET - 2) / sizeof(char);
    std::size_t width = columns + multi_byte_correction + non_printing_correction;
    LOG_DEBUG(logger, "Padding report", { { "width", width } });
    std::clog << '\r' << std::setw(width) << report << '\n';
}

/**
 * Show information about the running time of a command if it ran for long.
 *
 * @param last_command Most-recently run command.
 * @param exit_code Code with which the command exited.
 * @param delay Running time of the command in seconds.
 * @param columns Width of the terminal window.
 */
void report_command_status(std::string_view& last_command, int exit_code, double delay, std::size_t columns)
{
    LOG_DEBUG(
        logger, "Obtained last command details",
        { { "command", last_command }, { "exit_code", exit_code }, { "seconds", delay } }
    );
    if (delay <= 5)
    {
#ifdef NDEBUG
        return;
#endif
    }

#ifdef BASH
    // Remove the initial part (index and timestamp) of the command.
    last_command.remove_prefix(last_command.find(RIGHT_SQUARE_BRACKET[0]) + 2);
#endif
    last_command.remove_prefix(last_command.find_first_not_of(' '));
    last_command.remove_suffix(last_command.size() - 1 - last_command.find_last_not_of(' '));

    Interval interval(delay);
    write_report(last_command, exit_code, interval, columns);
    if (delay <= 10)
    {
        return;
    }
    bool terminal_focused = terminal_has_focus();
    LOG_DEBUG(logger, "Obtained focus details", { { "terminal_focused", terminal_focused } });
    if (!terminal_focused)
    {
        notify_desktop(last_command, exit_code, interval);
    }
}

/**
 * Set the title of the current terminal window (which should automatically set
 * the title of the current terminal tab). Show the primary prompt.
 *
 * The terminal title will be set to the basename of the current directory
 * followed by a slash, unless the current directory is the Linux/macOS root
 * directory: in which case, the title will be set to just a slash.
 *
 * The primary prompt will contain the current directory in full, unless the
 * terminal is narrow: in which case, it will contain the basename of the
 * current directory.
 *
 * @param pwd Current directory.
 * @param columns Width of the terminal window.
 * @param shlvl Current shell level.
 * @param git_repository_information_futures Git information providers.
 * @param venv_view Python virtual environment.
 */
void set_terminal_title_display_primary_prompt(
    std::size_t columns, std::string_view& pwd, int shlvl,
    std::future<std::string> git_repository_information_futures[], std::string_view& venv_view
)
{
    LOG_DEBUG(logger, "Obtained present working directory", { { "pwd", pwd } });
    std::size_t pwd_size = pwd.size();
    pwd.remove_prefix(pwd.rfind('/') + 1);
    std::clog << ESCAPE RIGHT_SQUARE_BRACKET "0;" << pwd << '/' << ESCAPE BACKSLASH;

    // Just a heuristic. The portion of the path up to the home directory gets
    // replaced with a tilde in my current configuration, so this is in no way
    // precise.
    if (pwd_size > 5 * columns / 8)
    {
        LOG_DEBUG(
            logger, "Displaying basename of current directory in prompt",
            { { "pwd_size", pwd_size }, { "columns", columns } }
        );
        std::cout << "\n " ESCAPE_CODE_DIRECTORY SHORT_DIRECTORY ESCAPE_CODE_COOKED_RESET;
    }
    else
    {
        LOG_DEBUG(
            logger, "Displaying full path of current directory in prompt",
            { { "pwd_size", pwd_size }, { "columns", columns } }
        );
        std::cout << "\n" HOST_ICON " " ESCAPE_CODE_HOST HOST ESCAPE_CODE_COOKED_RESET
                     "  " ESCAPE_CODE_DIRECTORY DIRECTORY ESCAPE_CODE_COOKED_RESET;
    }

    if (git_repository_information_futures[0].wait_for(std::chrono::milliseconds(30)) != std::future_status::ready)
    {
        std::cout << "  " << ESCAPE_CODE_GIT_UNAVAILABLE "unavailable" ESCAPE_CODE_COOKED_RESET;
    }
    else
    {
        std::string git_repository_head_information = git_repository_information_futures[0].get();
        if (!git_repository_head_information.empty())
        {
            std::cout << "  " << git_repository_head_information;
            if (git_repository_information_futures[1].wait_for(std::chrono::milliseconds(150))
                != std::future_status::ready)
            {
                std::cout << "  " ESCAPE_CODE_GIT_UNAVAILABLE "unavailable" ESCAPE_CODE_COOKED_RESET;
            }
            else
            {
                std::cout << git_repository_information_futures[1].get();
            }
        }
    }

    if (!venv_view.empty())
    {
        std::cout << "  " ESCAPE_CODE_VIRTUAL_ENVIRONMENT << venv_view << ESCAPE_CODE_COOKED_RESET;
    }
    std::cout << "\n";
    while (--shlvl > 0)
    {
        std::cout << "▶";
    }
    std::cout << PROMPT_SYMBOL " ";
}

/**
 * Actual entry point. The C++ standard forbids recursively calling `main`, so
 * the program code is written in this function instead.
 *
 * @param argc Number of command line arguments.
 * @param argv Command line arguments.
 *
 * @return Exit code.
 */
int main_internal(int const argc, char const* argv[])
{
    // Start another thread to obtain information about the current Git
    // repository.
    int constexpr git_repository_information_pieces = 2;
    std::promise<std::string> git_repository_information_promises[git_repository_information_pieces];
    std::future<std::string> git_repository_information_futures[git_repository_information_pieces];
    for (int i = 0; i < git_repository_information_pieces; ++i)
    {
        git_repository_information_futures[i] = git_repository_information_promises[i].get_future();
    }
    std::thread(
        [](std::promise<std::string> git_repository_head_information_promise,
           std::promise<std::string> git_repository_dirty_staged_untracked_information_promise)
        {
            GitRepository repository;
            git_repository_head_information_promise.set_value(repository.get_head_information());
            git_repository_dirty_staged_untracked_information_promise.set_value(
                repository.get_dirty_staged_untracked_information()
            );
        },
        std::move(git_repository_information_promises[0]), std::move(git_repository_information_promises[1])
    )
        .detach();

    std::string_view last_command(argv[1]);
    int exit_code = try_parse_number(argv[2], 1);
    // Support for parsing floating-point numbers is not consistent across
    // standard library implementations, so use a different function.
    double begin_ts = std::strtod(argv[3], nullptr);
    double end_ts = std::strtod(argv[4], nullptr);
    double delay = end_ts - begin_ts;
    std::size_t columns = try_parse_number(argv[5], 79);
    report_command_status(last_command, exit_code, delay, columns);

    std::string_view pwd(argv[6]);
    int shlvl = try_parse_number(argv[7], 1);
    std::string_view venv_view;
    char const* venv;
    if ((venv = getenv("VIRTUAL_ENV_PROMPT")) != nullptr)
    {
        venv_view = venv;
    }
    else if ((venv = getenv("VIRTUAL_ENV")) != nullptr)
    {
        venv_view = venv;
        venv_view.remove_prefix(venv_view.rfind('/') + 1);
    }
    set_terminal_title_display_primary_prompt(columns, pwd, shlvl, git_repository_information_futures, venv_view);

    return EXIT_SUCCESS;
}

int main(int const argc, char const* argv[])
{
    // Repeated keyboard interrupts cause this program to crash for unclear
    // reasons. Ignore them. It isn't expected to run for long, after all.
    std::signal(SIGINT, SIG_IGN);

    // For testing. Simulate dummy arguments so that the longer code path is
    // taken. Honour the standard requirement that the argument list be
    // null-terminated.
    if (argc == 2)
    {
        char const* argv[] = { "custom-prompt", "[] last_command", "0", "0", "3661.001", "79", "/", "1", nullptr };
        int constexpr argc = sizeof argv / sizeof *argv - 1;
        return main_internal(argc, argv);
    }

    return main_internal(argc, argv);
}
