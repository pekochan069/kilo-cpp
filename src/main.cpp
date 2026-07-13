#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <format>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <optional>
#include <print>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>
#include <ranges>
#include <functional>

#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/types.h>

using namespace std::string_view_literals;

// Types

using Termios = struct termios;

struct Config {
	Termios original_termios;
	size_t screen_cols;
	size_t screen_rows;
	size_t cursor_max_cols;
	size_t cursor_max_rows;
};

struct ColRow {
	size_t col;
	size_t row;
};

using WindowSize = ColRow;

using CursorPosition = ColRow;

using KiloError = std::runtime_error;
using IOCTLError = KiloError;
using ReadError = KiloError;
using WriteError = KiloError;
using FileReadError = KiloError;

enum Key {
	BACKSPACE = 127,
	ARROW_LEFT = 1000,
	ARROW_RIGHT = 1001,
	ARROW_UP = 1002,
	ARROW_DOWN = 1003,
	DELETE = 1004,
	HOME = 1005,
	END = 1006,
	PAGE_UP = 1007,
	PAGE_DOWN = 1008,
};

enum class Highlight {
	Normal,
	Number,
	Match,
};

struct Row {
	std::string row;
	std::string render;
	std::vector<Highlight> highlight;

	Row(std::string&& row) : row{std::move(row)}, render{}, highlight{}
	{}

	Row(std::string&& row, std::string&& render) : row{std::move(row)}, render{std::move(render)}, highlight{}
	{}
};

struct Syntax {
	Highlight flag;
	std::string_view filetype;
	std::vector<std::string_view> file_match;
};



// Data

constexpr const char CTRL_KEY = 0b00011111;
constexpr const size_t KILO_TABSTOP = 8;
constexpr const size_t KILO_QUIT_TIMES = 3;

static constexpr const std::string_view VERSION = "0.0.1"sv;
static constexpr const std::string_view WELCOME_MESSAGE = "Kilo editor -- version "sv;

static constexpr const size_t VERSION_LENGTH = VERSION.size();
static constexpr const size_t WELCOME_MESSAGE_PREFIX_LENGTH = WELCOME_MESSAGE.size();
static constexpr const size_t WELCOME_MESSAGE_LENGTH = WELCOME_MESSAGE_PREFIX_LENGTH + VERSION_LENGTH;

static const std::array<Syntax, 1> HIGHLIGHT_DB = {
	Syntax{
		.flag = Highlight::Number,
		.filetype = "c"sv,
		.file_match = { "c"sv, "h"sv, "cpp"sv, "hpp"sv }
	},
};



// Functions

auto string_split(std::string_view str, char delimiter) {
    return
        str
        | std::views::split(delimiter)
        | std::views::transform([](const auto& i) {
			return std::string_view(i);
		});
}

auto is_separator(const char c) -> bool {
	return std::isspace(c) || c == '\0' || (",.()+-/*=~%<>[];"sv).contains(c);
}



// Editor

class Kilo {
public:
	Kilo()
		: should_run{true}
		, raw_mode_enabled{false}
		, cursor_x{0}
		, cursor_y{0}
		, render_x{0}
		, num_rows{0}
		, row_off(0)
		, dirty{0}
		, quit_times{KILO_QUIT_TIMES}
		, find_last_match{0}
		, find_direction{0}
		, saved_highlight_line{0}
		, saved_highlight{}
		, path{std::nullopt}
		, filename{std::nullopt}
		, syntax{std::nullopt}
		, status_message{}
		, status_message_time{std::chrono::steady_clock::now()}
		, rows{}
		, buffer{} {
		Termios original_termios;
		if (tcgetattr(STDIN_FILENO, &original_termios)) {
			this->die("tcgetattr");
		}

		const std::expected<WindowSize, KiloError> window_size = this->get_window_size();
		if (!window_size.has_value()) {
			this->die(window_size.error().what());
		}

		this->config = {
			.original_termios = original_termios,
			.screen_cols = window_size->col,
			.screen_rows = window_size->row - 2,
			.cursor_max_cols = window_size->col > 1 ? window_size->col - 2 : 0,
			.cursor_max_rows = window_size->row > 0 ? window_size->row - 1 : 0,
		};
	}
	~Kilo() {
		const auto clear_screen_result = this->clear_screen();

		if (!clear_screen_result.has_value()) {
			this->die(clear_screen_result.error().what());
		}

		if (this->raw_mode_enabled) {
			this->disable_raw_mode();
		}
	}

	Kilo(Kilo&) = delete;
	Kilo(Kilo&&) = delete;
	Kilo& operator=(const Kilo&) = delete;
	Kilo& operator=(Kilo&&) = delete;

	auto run(std::optional<const char*> file_path) -> void {
		this->enable_raw_mode();
		if (file_path.has_value()) {
			this->path = file_path;
			this->read_file(file_path.value());
		}

		while (this->should_run) {
			refresh_screen();

			const int64_t c = read_key();

			const auto editor_process_keypress_result = process_keypress(c);
			if (!editor_process_keypress_result.has_value()) {
				this->die(editor_process_keypress_result.error().what());
			}
		}
	}

	auto set_status_message(std::string&& message) -> void {
		this->status_message = std::move(message);
		this->status_message_time = std::chrono::steady_clock::now();
	}

private:
	// Lifecycle

	auto die(const std::string_view error_message) -> void {
		[[maybe_unused]] auto result = this->clear_screen();

		if (this->raw_mode_enabled) {
			this->disable_raw_mode();
		}

		std::print("{}\r\n", error_message);
		std::generic_category().message(errno);
		std::exit(1);
	}



	// Terminal

	auto disable_raw_mode() -> void {
		if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &this->config.original_termios)) {
			this->die("tcsetattr");
		}
	}

	auto enable_raw_mode() -> void {
		Termios raw = this->config.original_termios;
		raw.c_cflag &= ~(CS8);
		raw.c_lflag &= ~(ECHO | ICANON | ISIG | IEXTEN); // disable echo, canonical mode, SIGINT (ctrl+c), SIGSTSP (ctrl+z), ctrl+c
		raw.c_iflag &= ~(IXOFF | IXON | ICRNL | BRKINT | INPCK | ISTRIP); // disable (ctrl+s, ctrl+q), \r -> \n translation
		raw.c_oflag &= ~(OPOST); // disable all output processing (includes \r -> \n translation)

		raw.c_cc[VMIN] = 0;
		raw.c_cc[VTIME] = 1;

		if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw)) {
			this->die("tcsetattr");
		}

		this->raw_mode_enabled = true;
	}

	auto read_key() -> int64_t {
		char c;

		int nread;
		while ((nread = read(STDIN_FILENO, &c, 1)) != 1) {
			if (nread == -1 && errno != EAGAIN) {
				this->die("read");
			}
		}

		if (c == '\x1b') {
			char seq[3];

			if (!this->read_stdin(&seq[0]).has_value()) {
				return '\x1b';
			}
			if (!this->read_stdin(&seq[1]).has_value()) {
				return '\x1b';
			}

			if (seq[0] == '[') {
				if (seq[1] >= '0' && seq[1] <= '9') {
					if (!this->read_stdin(&seq[2]).has_value()) {
						return '\x1b';
					}
					if (seq[2] == '~') {
						switch (seq[1]) {
							case '1': {
								return HOME;
							}
							case '3': {
								return DELETE;
							}
							case '4': {
								return END;
							}
							case '5': {
								return PAGE_UP;
							}
							case '6': {
								return PAGE_DOWN;
							}
							case '7': {
								return HOME;
							}
							case '8': {
								return END;
							}
						}
					}
				} else {
					switch (seq[1]) {
						case 'A': {
							return ARROW_UP;
						}
						case 'B': {
							return ARROW_DOWN;
						}
						case 'C': {
							return ARROW_RIGHT;
						}
						case 'D': {
							return ARROW_LEFT;
						}
						case 'F': {
							return END;
						}
						case 'H': {
							return HOME;
						}
					}
				} 
			} else if (seq[0] == 'O') {
				switch (seq[1]) {
					case 'F': {
						return END;
					}
					case 'H': {
						return HOME;
					}
				}
			}

			return '\x1b';
		}

		return c;
	}

	auto get_cursor_position() -> std::expected<CursorPosition, KiloError> {
		if (write(STDOUT_FILENO, "\x1b[6n", 4) != 4) {
			return std::unexpected(WriteError("Cannot write"));
		}

		size_t i = 0;
		char buf[32];

		while (i < sizeof(buf) - 1) {
			if (read(STDIN_FILENO, &buf[i], 1) != 1) {
				break;
			}
			if (buf[i] == 'R') {
				break;
			}

			++i;
		}
		buf[i] = '\0';

		if (buf[0] != '\x1b' || buf[1] != '[') {
			return std::unexpected(KiloError("Invalid window size query"));
		}

		int rows = 0;
		int cols = 0;

		if (std::sscanf(&buf[2], "%d;%d", &rows, &cols) != 2) {
			return std::unexpected(KiloError("Invalid window size query"));
		}

		const WindowSize window_size = {.col = static_cast<size_t>(cols), .row = static_cast<size_t>(rows)};

		return window_size;
	} 

	auto get_window_size_manual() -> std::expected<WindowSize, KiloError> {
		if (write(STDOUT_FILENO, "\x1b[999C\x1b[999B", 12) != 12) {
			return std::unexpected(IOCTLError("Cannot move cursor to bottom right"));
		}

		return this->get_cursor_position();
	}

	auto get_window_size() -> std::expected<WindowSize, KiloError> {
		struct winsize ws;

		if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == -1 || ws.ws_col == 0) {
			return this->get_window_size_manual();
		}
		
		const WindowSize window_size = {
			.col = ws.ws_col,
			.row = ws.ws_row,
		};

		return window_size;
	}



	// Syntax Highlighting

	auto update_syntax(Row& row) -> void {
		row.highlight = std::vector(row.render.size(), Highlight::Normal);

		int64_t previous_separator = 1;

		const size_t render_size = row.render.size();
		size_t i = 0;
		while (i < render_size) {
			const char c = row.render[i];
			const Highlight previous_highlight = (i > 0) ? row.highlight[i - 1] : Highlight::Normal;

			if ((std::isdigit(c) && (previous_separator || previous_highlight == Highlight::Number)) || (c == '.' && previous_highlight == Highlight::Number && i + 1 < render_size && std::isdigit(row.render[i + 1]))) {
				row.highlight[i] = Highlight::Number;
				++i;
				previous_separator = 0;
				continue;
			}

			previous_separator = is_separator(c);
			++i;
		}
	}

	auto syntax_to_color(const Highlight highlight) -> int64_t {
		switch (highlight) {
			break; case Highlight::Number: {
				return 31;
			}
			break; case Highlight::Match: {
				return 34;
			}
			break; default: {
				return 37;
			}
		}
	}



	// Row Operations

	auto render_row(const std::string& row) -> std::string {
		std::string render{};

		for (const char c : row) {
			if (c == '\t') {
				// for (size_t i = 0 ; i < KILO_TABSTOP; ++i) {
				// 	render.push_back(' ');
				// }
				render.append(KILO_TABSTOP, ' ');
			} else {
				render.push_back(c);
			}
		}

		return render;
	}

	auto update_row(Row& row) -> void {
		row.render = this->render_row(row.row);

		this->update_syntax(row);
	}

	auto insert_row(const size_t at, std::string&& row) -> void {
		if (at > this->num_rows) {
			return;
		}

		std::string render = this->render_row(row);

		this->rows.insert(this->rows.begin() + at, Row{std::move(row), std::move(render)});
		this->update_syntax(this->rows[at]);
		this->num_rows += 1;
		this->dirty += 1;
	}

	auto row_render_x_to_cursor_x(const Row& row, const size_t rx) -> size_t {
		const size_t row_size = row.row.size();
		size_t current_rx = 0;

		size_t cx = 0;
		for (; cx < row_size; ++cx) {
			if (row.row[cx] == '\t') {
				current_rx += (KILO_TABSTOP - 1) - (current_rx % KILO_TABSTOP);
			}
			current_rx += 1;

			if (current_rx > rx) {
				return cx;
			}
		}

		return cx;
	}

	auto row_cursor_x_to_render_x() -> size_t {
		const Row& row = this->rows[this->cursor_y];
		
		size_t render_x = 0;

		for (size_t j = 0; j < this->cursor_x; ++j) {
			if (row.row[j] == '\t') {
				render_x += (KILO_TABSTOP - 1) - (render_x % KILO_TABSTOP);
			}

			render_x += 1;
		}

		return render_x;
	}

	auto row_insert_char(Row& row, const size_t at, const char c) -> void {
		const size_t cursor_x = at > row.row.size() ? row.row.size() : at;
		row.row.insert(cursor_x, 1, c);
		this->update_row(row);
		this->dirty += 1;
	}

	auto row_append_string(Row& row, const std::string_view str) -> void {
		row.row.insert(row.row.end(), str.cbegin(), str.cend());
		this->update_row(row);
		this->dirty += 1;
	}


	auto row_delete_char(Row& row, const size_t at) -> void {
		if (at >= row.row.size()) {
			return;
		}

		row.row.erase(at, 1);
		this->update_row(row);
		this->dirty += 1;
	}

	auto delete_row(const size_t at) -> void {
		if (this->num_rows <= at) {
			return;
		}

		this->rows.erase(this->rows.begin() + at);

		this->num_rows -= 1;
		this->dirty += 1;
	}



	// Editor Operations

	auto insert_char(const char c) -> void {
		if (this->cursor_y == this->num_rows) {
			this->insert_row(this->num_rows, "");
		}

		this->row_insert_char(this->rows[this->cursor_y], this->cursor_x, c);
		this->cursor_x += 1;
	}

	auto delete_char() {
		if (this->cursor_y == this->num_rows) {
			return;
		}
		if (this->cursor_x == 0 && this->cursor_y == 0) [[unlikely]] {
			return;
		}

		if (this->cursor_x > 0) {
			if (this->cursor_x == this->rows[this->cursor_y].row.size() + 1) {
				if (this->cursor_y + 1 >= this->num_rows) {
					return;
				}
				this->row_append_string(this->rows[this->cursor_y], this->rows[this->cursor_y + 1].row);
				this->delete_row(this->cursor_y + 1);
			} else {
				this->row_delete_char(this->rows[this->cursor_y], this->cursor_x - 1);
			}

			this->cursor_x -= 1;
		} else {
			this->cursor_x = this->rows[this->cursor_y - 1].row.size();
			this->row_append_string(this->rows[this->cursor_y - 1], this->rows[this->cursor_y].row);
			this->delete_row(this->cursor_y);
			this->cursor_y -= 1;
		}
	}

	auto insert_new_line() -> void {
		if (this->cursor_x == 0) {
			this->insert_row(this->cursor_y, "");
		} else {
			this->insert_row(this->cursor_y + 1, this->rows[this->cursor_y].row.substr(this->cursor_x));
			this->rows[this->cursor_y].row.resize(this->cursor_x);
			this->update_row(this->rows[this->cursor_y]);
		}

		this->cursor_y += 1;
		this->cursor_x = 0;
	}



	// IO

	auto read_stdin() -> std::expected<char, KiloError> {
		char c;

		if (read(STDIN_FILENO, &c, 1) != 1) {
			return std::unexpected(ReadError("read failed"));
		}

		return c;
	}

	auto read_stdin(char* c) -> std::expected<void, KiloError> {
		if (read(STDIN_FILENO, c, 1) != 1) {
			return std::unexpected(ReadError("read failed"));
		}

		return {};
	}

	auto write_stdout(const char* buffer, const size_t buffer_size) -> std::expected<void, KiloError> {
		if (write(STDOUT_FILENO, buffer, buffer_size) != static_cast<ssize_t>(buffer_size)) {
			return std::unexpected(WriteError("write failed"));
		}

		return {};
	}

	auto read_file(const std::string& path) -> void {
		std::ifstream ifs{path};
		if (!ifs.is_open()) {
			this->die("Cannot open file at " + std::string{path});
		}

		size_t line_num = 0;
		while (true) {
			std::string line{};

			if (!std::getline(ifs, line)) {
				break;
			}

			this->insert_row(line_num, std::move(line));
			line_num += 1;
		}

		ifs.close();	

		const std::string_view path_view = std::string_view{path};
		const size_t last_slash = path_view.rfind('/');
		const std::string_view filename = path_view.substr(last_slash == path_view.npos ? 0 : (last_slash + 1));
		
		this->filename = filename;

		const std::string_view file_extension_view = std::string_view{this->filename.value()};
		const size_t last_dot = file_extension_view.rfind('.');
		const std::string_view file_extension = file_extension_view.substr(last_dot == file_extension_view.npos ? 0 : (last_dot + 1));

		std::optional<Syntax> new_syntax{std::nullopt};

		for (const Syntax& syntax : HIGHLIGHT_DB) {
			for (auto file_match : syntax.file_match) {
				if (file_match == file_extension) {
					new_syntax = syntax;
					break;
				}
			}
			if (!new_syntax) {
				break;
			}
		}

		std::exchange(this->syntax, std::move(new_syntax));

		this->dirty = 0;
	}

	auto write_file() -> void {
		if (!this->path) {
			this->path = this->prompt("Save as");

			if (!this->path.has_value()) {
				this->set_status_message("Save aborted");
				return;
			}

			const std::string_view path_view = std::string_view{this->path.value()};
			const size_t last_slash = path_view.rfind('/');
			const std::string_view filename = path_view.substr(last_slash == path_view.npos ? 0 : (last_slash + 1));
			
			this->filename = filename;
		}

		std::ofstream ofs{this->path.value()};

		if (!ofs.is_open()) {
			this->set_status_message("Can't save!");
			return;
		}

		for (const Row& row : this->rows) {
			ofs << row.row << '\n';
		}

		ofs.close();

		this->dirty = 0;
		this->set_status_message(std::format("File saved at {}", this->path.value()));
	}



	// Find
	auto find_callback(const std::string_view query, const int64_t key) -> void {
		if (!this->saved_highlight.empty()) {
			this->rows[this->saved_highlight_line].highlight = this->saved_highlight;
			this->saved_highlight.clear();
		}

		if (key == '\r' || key == '\x1b') {
			this->find_last_match = -1;
			this->find_direction = 1;

			return;
		} else if (key == ARROW_RIGHT || key == ARROW_DOWN) {
			this->find_direction = 1;
		}
		else if (key == ARROW_LEFT || key == ARROW_UP) {
			this->find_direction = -1;
		} else {
			this->find_last_match = -1;
			this->find_direction = 1;
		}

		if (this->find_last_match == -1) {
			this->find_direction = 1;
		}

		int64_t current = this->find_last_match;

		for (size_t i = 0; i < this->num_rows; ++i) {
			current += this->find_direction;

			if (current == -1) {
				current = this->num_rows - 1;
			} else if (current == static_cast<int64_t>(this->num_rows)) {
				current = 0;
			}

			Row& row = this->rows[current];

			const size_t find = row.render.find(query);
			if (find != std::string::npos) {
				this->find_last_match = current;
				this->cursor_y = static_cast<size_t>(current);
				this->cursor_x = this->row_render_x_to_cursor_x(row, find);
				this->row_off = this->num_rows;

				this->saved_highlight_line = current;
				this->saved_highlight = row.highlight;

				for (size_t i = find; i < find + query.size(); ++i) {
					row.highlight[i] = Highlight::Match;
				}

				break;
			}
		}
	}

	auto find() {
		const size_t original_cursor_x = this->cursor_x;
		const size_t original_cursor_y = this->cursor_y;
		const size_t original_col_off = this->col_off;
		const size_t original_row_off = this->row_off;

		std::optional<std::string> optional_query = this->prompt("Search", [this](const std::string_view query, const int64_t key){this->find_callback(query, key);});
		if (!optional_query) {
			this->cursor_x = original_cursor_x;
			this->cursor_y = original_cursor_y;
			this->col_off = original_col_off;
			this->row_off = original_row_off;
		}
	}



	// Buffer

	auto clear_buffer() -> void {
		this->buffer.clear();
	}

	auto append_buffer(const char c) -> void {
		this->buffer.push_back(c);
	}

	auto append_buffer(const std::initializer_list<char> characters) -> void {
		this->buffer.insert(this->buffer.end(), characters);
	}

	auto append_buffer(const char* characters) -> void {
		this->buffer.insert(this->buffer.end(), characters, characters + std::strlen(characters));
	}

	auto append_buffer(const char* characters, const size_t length) -> void {
		this->buffer.insert(this->buffer.end(), characters, characters + length);
	}

	auto append_buffer(const std::string_view characters) -> void {
		this->buffer.insert(this->buffer.end(), characters.cbegin(), characters.cend());
	}

	auto append_buffer(const std::string_view characters, const size_t length) -> void {
		this->buffer.insert(this->buffer.end(), characters.cbegin(), characters.cbegin() + length);
	}

	auto append_buffer(const std::string& characters) -> void {
		this->buffer.insert(this->buffer.end(), characters.cbegin(), characters.cend());
	}

	auto append_buffer(const std::string& characters, const size_t length) -> void {
		this->buffer.insert(this->buffer.end(), characters.cbegin(), characters.cbegin() + length);
	}

	auto write_buffer() -> std::expected<void, KiloError> {
		return this->write_stdout(this->buffer.data(), this->buffer.size());
	}



	// Input

	auto prompt(const std::string_view prompt, std::optional<std::function_ref<void(const std::string_view, const int64_t)>> callback = std::nullopt) -> std::optional<std::string> {
		std::string buffer{};
		buffer.reserve(128);

		while (true) {
			this->set_status_message(std::format("{}: {} (ESC to cancel)", prompt, buffer));
			this->refresh_screen();

			const int64_t c = this->read_key();

			if (c == '\x1b') {
				this->set_status_message("");
				if (callback.has_value()) {
					callback.value()(std::string_view{buffer}, c);
				}
				return std::nullopt;
			} else if (c == '\r') {
				if (buffer.size() != 0) {
					this->set_status_message(std::string{""});
					if (callback.has_value()) {
						callback.value()(std::string_view{buffer}, c);
					}
					return buffer;
				}
			} else if (c == BACKSPACE || c == (CTRL_KEY & 'h')) {
				if (buffer.size() > 0) {
					buffer.erase(buffer.size() - 1);
				}
			} else if (!std::iscntrl(c) && c < 128) {
				buffer.push_back(c);
			}

			if (callback.has_value()) {
				callback.value()(std::string_view{buffer}, c);
			}
		}
	}

	auto process_keypress(const int64_t c) -> std::expected<void, KiloError> {
		switch (c) {
			break; case CTRL_KEY & 'q': {
				if (this->dirty > 0 && this->quit_times > 0) {
					this->set_status_message(std::format("File has unsaved changes. Press Ctrl-Q {} times to quit.", this->quit_times));
					this->quit_times -= 1;
					return {};
				}
				this->process_quit();
			}

			break; case CTRL_KEY & 's': {
				this->process_save();
			}

			break; case CTRL_KEY & 'f': {
				this->process_find();
			}

			break; case '\r': {
				this->process_enter();
			}

			break; case BACKSPACE: case CTRL_KEY & 'h': {
				this->process_backspace();
			}

			// Move Cursor
			break; case ARROW_LEFT: {
				this->process_arrow_left();
			}
			break; case ARROW_RIGHT: {
				this->process_arrow_right();
			}
			break; case ARROW_UP: {
				this->process_arrow_up();
			}
			break; case ARROW_DOWN: {
				this->process_arrow_down();	
			}

			break; case DELETE: {
				this->process_delete();
			}

			break; case HOME: {
				this->process_home();
			}
			break; case END: {
				this->process_end();
			}
			break; case PAGE_UP: {
				this->process_page_up();
			}
			break; case PAGE_DOWN: {
				this->process_page_down();
			}

			// Ignored
			break; case CTRL_KEY & 'l': {}
			break; case '\x1b': {}

			break; default: {
				this->insert_char(c);
			}
		}

		quit_times = KILO_QUIT_TIMES;

		if (this->cursor_y < this->num_rows) {
			const size_t row_size = this->rows[this->cursor_y].row.size();
			if (this->cursor_x >= row_size) {
				this->cursor_x = row_size;
			}
		}

		return {};
	}

	auto process_quit() -> void {
		this->should_run = false;
	}

	auto process_save() -> void {
		this->write_file();
	}

	auto process_find() -> void {
		this->find();
	}

	auto process_enter() -> void {
		this->insert_new_line();
	}

	auto process_backspace() -> void {
		this->delete_char();
	}

	auto process_arrow_left() -> void {
		if (this->cursor_x > 0) {
			this->cursor_x -= 1;
		}
	}

	auto process_arrow_right() -> void {
		if (this->cursor_y < this->num_rows && this->cursor_x < this->rows[this->cursor_y].row.size()) {
			this->cursor_x += 1;
		}
	}

	auto process_arrow_up() -> void {
		if (this->cursor_y > 0) {
			this->cursor_y -= 1;
		}
	}

	auto process_arrow_down() -> void {
		if (this->cursor_y < this->num_rows) {
			this->cursor_y += 1;
		}
	}

	auto process_delete() -> void {
		this->cursor_x += 1;
		this->process_backspace();
	}

	auto process_home() -> void {
		this->cursor_x = 0;
	}

	auto process_end() -> void {
		if (this->cursor_y < this->num_rows) {
			this->cursor_x = this->rows[this->cursor_y].row.size();
		}
	}

	auto process_page_up() -> void {
		const size_t screen_rows = this->config.screen_rows - 1;
		this->cursor_y -= this->cursor_y < screen_rows ? this->cursor_y : screen_rows;
		this->row_off -= this->row_off < screen_rows ? this->row_off : screen_rows;
	}

	auto process_page_down() -> void {
		const size_t screen_rows = this->config.screen_rows - 1;
		this->cursor_y += screen_rows;
		if (this->cursor_y > this->num_rows) {
			this->cursor_y = this->num_rows;
		}
		this->row_off += screen_rows;
		if (this->row_off > this->num_rows) {
			this->row_off = this->num_rows;
		}
	}



	// Output

	auto clear_screen() -> std::expected<void, KiloError> {
		return this->write_stdout("\x1b[?25l\x1b[2J\x1b[H", 13);
	}

	auto clear_screen_to_buffer() -> void {
		this->append_buffer({'\x1b', '[', '?', '2', '5', 'l'});
		// this->append_buffer({'\x1b', '[', '2', 'J'});
		this->append_buffer({'\x1b', '[', 'H'});
	}

	auto scroll() -> void {
		this->render_x = 0;
		if (this->cursor_y < this->num_rows) {
			this->render_x = this->row_cursor_x_to_render_x();
		}

		if (this->cursor_y < this->row_off) {
			this->row_off = cursor_y;
		}
		if (this->cursor_y >= this->row_off + this->config.screen_rows) {
			this->row_off = this->cursor_y - this->config.screen_rows + 1;
		}
		if (this->render_x < this->col_off) {
			this->col_off = render_x;
		}
		if (this->render_x >= this->col_off + this->config.screen_cols) {
			this->col_off = this->render_x - this->config.screen_cols + 1;
		}
	}

	auto draw_empty_screen() -> void {
		for (size_t y = 0; y < this->config.screen_rows; ++y) {
			if (y == this->config.screen_rows / 3) [[unlikely]] {
				if (this->config.screen_cols < WELCOME_MESSAGE_LENGTH) {
					size_t length = this->config.screen_cols;
					this->append_buffer(WELCOME_MESSAGE.cbegin(), length);
				} else {
					size_t length = WELCOME_MESSAGE_LENGTH;
					size_t padding = (this->config.screen_cols - length) / 2;

					this->buffer.push_back('~');
					padding -= 1;

					this->append_buffer(std::string(padding, ' ' ));
					this->append_buffer(WELCOME_MESSAGE.cbegin(), WELCOME_MESSAGE_PREFIX_LENGTH);
					this->append_buffer(VERSION.cbegin(), VERSION_LENGTH);
				}
			} else {
				this->buffer.push_back('~');
			}

			this->append_buffer({'\x1b', '[', 'K'});
			this->append_buffer({'\r', '\n'});
		}
	}

	auto draw_rows() -> void {
		if (this->num_rows == 0) {
			this->draw_empty_screen();
			return;
		}
		
		for (size_t y = 0; y < this->config.screen_rows; ++y) {
			const size_t file_row = y + this->row_off;

			if (file_row >= this->num_rows) {
				this->buffer.push_back('~');
			} else {
				size_t len = this->rows[file_row].render.size() < this->col_off ? 0 : this->rows[file_row].render.size() - this->col_off;

				if (len > this->config.screen_cols) {
					len = this->config.screen_cols;
				}

				int64_t current_color = -1;

				for (size_t j = 0; j < len; ++j) {
					const size_t index = this->col_off + j;
					const char c = this->rows[file_row].render[index];
					const Highlight hl = this->rows[file_row].highlight[index];

					switch (hl) {
						break; case Highlight::Normal: {
							if (current_color != -1) {
								this->append_buffer({'\x1b', '[', '3', '9', 'm'});
								current_color = -1;
							}

							this->append_buffer(c);
						}
						break; default: {
							const int64_t color = this->syntax_to_color(hl);
							if (color != current_color) {
								current_color = color;
								this->append_buffer(std::format("\x1b[{:d}m", color));
							}

							this->append_buffer(c);
						}
					}
				}

				this->append_buffer({'\x1b', '[', '3', '9', 'm'});
			}

			this->append_buffer({'\x1b', '[', 'K'});
			this->append_buffer({'\r', '\n'});
		}
	}

	auto draw_status_bar() -> void {
		const std::string status = std::format("{} - {} lines{}", this->filename.has_value() ? this->filename.value() : "[No Name]", this->num_rows, this->dirty > 0 ? " (modified)" : "");
		const size_t status_length = status.length();

		const std::string right = std::format("{} | {}:{}/{}", this->syntax.has_value() ? this->syntax.value().filetype : "no ft", this->cursor_y + 1, this->cursor_x + 1, this->num_rows);
		const size_t right_length = right.length();

		this->append_buffer({'\x1b', '[', '7', 'm'});

		const size_t length = status_length > this->config.screen_cols ? this->config.screen_cols : status_length;
		this->append_buffer(status, length);

		for (size_t i = status_length; i < this->config.screen_cols; ++i) {
			if (this->config.screen_cols - i == right_length) [[unlikely]] {
				this->append_buffer(right);
				break;
			} else {
				this->append_buffer(' ');
			}
		}
		this->append_buffer({'\x1b', '[', 'm'});
		this->append_buffer({'\r', '\n'});
	}

	auto draw_message_bar() -> void {
		this->append_buffer({'\x1b', '[', 'K'});

		const size_t length = this->status_message.size() > this->config.screen_cols ? this->config.screen_cols : this->status_message.size();

		const size_t time_diff = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - this->status_message_time).count();

		if (length > 0 && time_diff < 5) {
			this->append_buffer(this->status_message, length);
		}
	}

	auto refresh_screen() -> void {
		this->scroll();

		this->clear_buffer();

		this->clear_screen_to_buffer();

		this->draw_rows();
		this->draw_status_bar();
		this->draw_message_bar();

		const std::string buffer = std::format("\x1b[{};{}H", (this->cursor_y - this->row_off) + 1, (this->render_x - this->col_off) + 1);
		this->buffer.append_range(buffer);

		// this->buffer.insert(this->buffer.end(), {'\x1b', '[', 'H'});
		this->buffer.insert(this->buffer.end(), {'\x1b', '[', '?', '2', '5', 'h'});

		const auto write_buffer_result = this->write_buffer();
		if (!write_buffer_result.has_value()) {
			this->die(write_buffer_result.error().what());
		}
	}

private:
	bool should_run;

	bool raw_mode_enabled;

	size_t cursor_x;
	size_t cursor_y;
	size_t render_x;
	size_t num_rows;
	size_t col_off;
	size_t row_off;
	size_t dirty;
	size_t quit_times;
	int64_t find_last_match;
	size_t find_direction;
	size_t saved_highlight_line;
	std::vector<Highlight> saved_highlight;

	std::optional<std::string> path;
	std::optional<std::string_view> filename;
	std::optional<Syntax> syntax;

	std::string status_message;
	std::chrono::time_point<std::chrono::steady_clock> status_message_time;

	std::vector<Row> rows;
	std::vector<char> buffer;

	Config config;
};

int main(int argc, const char* argv[]) {
	// std::this_thread::sleep_for(std::chrono::seconds(10));

	Kilo kilo{};

	kilo.set_status_message("HELP: Ctrl-S = save | Ctrl-Q = quit | Ctrl-F = find");
	if (argc >= 2) {
		kilo.run(argv[1]);
	} else {
		kilo.run(std::nullopt);
	}

	return 0;
}
