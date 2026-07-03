#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <format>
#include <initializer_list>
#include <print>
#include <stdexcept>
#include <system_error>
#include <vector>

#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/types.h>

using namespace std::string_view_literals;

// Types

using Termios = struct termios;

struct EditorConfig {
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

enum EditorKey {
	ARROW_LEFT = 1000,
	ARROW_RIGHT = 1001,
	ARROW_UP = 1002,
	ARROW_DOWN = 1003,

	HOME = 1004,
	END = 1005,
	PAGE_UP = 1006,
	PAGE_DOWN = 1007,

	DELETE = 1010,
};



// Data

constexpr char CTRL_KEY = 0b00011111;

static constexpr const std::string_view VERSION = "0.0.1"sv;
static constexpr const std::string_view WELCOME_MESSAGE = "Kilo editor -- version "sv;

static constexpr const size_t VERSION_LENGTH = VERSION.size();
static constexpr const size_t WELCOME_MESSAGE_PREFIX_LENGTH = WELCOME_MESSAGE.size();
static constexpr const size_t WELCOME_MESSAGE_LENGTH = WELCOME_MESSAGE_PREFIX_LENGTH + VERSION_LENGTH;



// Editor

class Kilo {
public:
	Kilo(): raw_mode_enabled{false}, buffer{}, cursor_x{0}, cursor_y{0}, row{}, num_rows{0} {
		Termios original_termios;
		if (tcgetattr(STDIN_FILENO, &original_termios)) {
			this->die("tcgetattr");
		}

		const std::expected<WindowSize, KiloError> window_size = this->get_window_size();
		if (!window_size.has_value()) {
			this->die(window_size.error().what());
		}

		this->editor_config = {
			.original_termios = original_termios,
			.screen_cols = window_size->col,
			.screen_rows = window_size->row,
			.cursor_max_cols = window_size->col > 1 ? window_size->col - 2 : 0,
			.cursor_max_rows = window_size->row > 0 ? window_size->row - 1 : 0,
		};
	}
	~Kilo() {
		if (this->raw_mode_enabled) {
			this->disable_raw_mode();
		}
	}

	Kilo(Kilo&) = delete;
	Kilo(Kilo&&) = delete;
	Kilo& operator=(const Kilo&) = delete;
	Kilo& operator=(Kilo&&) = delete;

	auto run() -> void {
		enable_raw_mode();

		while (true) {
			editor_refresh_screen();

			const int64_t c = editor_read_key();

			const auto editor_process_keypress_result = editor_process_keypress(c);
			if (!editor_process_keypress_result.has_value()) {
				this->die(editor_process_keypress_result.error().what());
			}
		}
	}

private:
	// Lifecycle

	auto die(const std::string_view error_message) -> void {
		[[maybe_unused]] auto result = this->editor_clear_screen();

		if (this->raw_mode_enabled) {
			this->disable_raw_mode();
		}

		std::print("{}\r\n", error_message);
		std::generic_category().message(errno);
		std::exit(1);
	}



	// Terminal

	auto disable_raw_mode() -> void {
		if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &this->editor_config.original_termios)) {
			this->die("tcsetattr");
		}
	}

	auto enable_raw_mode() -> void {
		Termios raw = this->editor_config.original_termios;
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

	auto editor_read_key() -> int64_t {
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

	auto write_stdout(const char* buffer, size_t buffer_size) -> std::expected<void, KiloError> {
		if (write(STDOUT_FILENO, buffer, buffer_size) != static_cast<ssize_t>(buffer_size)) {
			return std::unexpected(WriteError("write failed"));
		}

		return {};
	}

	auto editor_open() {
		this->row = "Hello, world!";
		this->num_rows = 1;
	}



	// Buffer

	auto clear_buffer() -> void {
		this->buffer.clear();
	}

	auto append_buffer(std::initializer_list<char> characters) -> void {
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

	auto append_buffer(const std::string& characters) -> void {
		this->buffer.insert(this->buffer.end(), characters.cbegin(), characters.cend());
	}

	auto write_buffer() -> std::expected<void, KiloError> {
		return this->write_stdout(this->buffer.data(), this->buffer.size());
	}



	// Input

	auto editor_process_keypress(const int64_t c) -> std::expected<void, KiloError> {
		switch (c) {
			// Quit
			break; case CTRL_KEY & 'q': {
				const auto clear_screen_result = this->editor_clear_screen();

				if (!clear_screen_result.has_value()) {
					this->die(clear_screen_result.error().what());
				}

				exit(0);
			}

			// Move Cursor
			break; case ARROW_LEFT: {
				if (this->cursor_x > 0) {
					this->cursor_x -= 1;
				}
			}
			break; case ARROW_RIGHT: {
				if (this->cursor_x < this-> editor_config.cursor_max_cols) {
					this->cursor_x += 1;
				}
			}
			break; case ARROW_UP: {
				if (this->cursor_y > 0) {
					this->cursor_y -= 1;
				}
			}
			break; case ARROW_DOWN: {
				if (this->cursor_y < this->editor_config.cursor_max_rows) {
					this->cursor_y += 1;
				}
			}

			break; case HOME: {
				this->cursor_x = 0;
			}
			break; case END: {
				this->cursor_x = this->editor_config.cursor_max_cols;
			}
			break; case PAGE_UP: {
				this->cursor_y = 0;
			}
			break; case PAGE_DOWN: {
				this->cursor_y = this->editor_config.cursor_max_rows;
			}
		}

		return {};
	}



	// Output

	auto editor_clear_screen() -> std::expected<void, KiloError> {
		return this->write_stdout("\x1b[?25l\x1b[2J\x1b[H", 13);
	}

	auto editor_clear_screen_to_buffer() -> void {
		this->append_buffer({'\x1b', '[', '?', '2', '5', 'l'});
		// this->append_buffer({'\x1b', '[', '2', 'J'});
		this->append_buffer({'\x1b', '[', 'H'});
	}

	auto editor_draw_rows() -> void {
		for (size_t y = 0; y < this->editor_config.screen_rows; ++y) {
			if (y == 0) [[unlikely]] {
				if (this->editor_config.screen_cols < WELCOME_MESSAGE_LENGTH) {
					size_t length = this->editor_config.screen_cols;
					this->append_buffer(WELCOME_MESSAGE.cbegin(), length);
				} else {
					size_t length = WELCOME_MESSAGE_LENGTH;
					size_t padding = (this->editor_config.screen_cols - length) / 2;

					this->append_buffer(std::string(padding, ' ' ));
					this->append_buffer(WELCOME_MESSAGE.cbegin(), WELCOME_MESSAGE_PREFIX_LENGTH);
					this->append_buffer(VERSION.cbegin(), VERSION_LENGTH);
					this->append_buffer(std::string(padding, ' '));
				}
			} else {
				this->buffer.push_back('~');
			}

			this->append_buffer({'\x1b', '[', 'K'});
			if (y < this->editor_config.screen_rows - 1) {
				this->append_buffer({'\r', '\n'});
			}
		}
	}

	void editor_refresh_screen() {
		this->clear_buffer();

		this->editor_clear_screen_to_buffer();

		this->editor_draw_rows();

		const std::string buffer = std::format("\x1b[{};{}H", this->cursor_y + 2, this->cursor_x + 3);
		this->buffer.append_range(buffer);

		// this->buffer.insert(this->buffer.end(), {'\x1b', '[', 'H'});
		this->buffer.insert(this->buffer.end(), {'\x1b', '[', '?', '2', '5', 'h'});

		const auto write_buffer_result = this->write_buffer();
		if (!write_buffer_result.has_value()) {
			this->die(write_buffer_result.error().what());
		}
	}

private:
	bool raw_mode_enabled;
	EditorConfig editor_config;
	std::vector<char> buffer;

	size_t cursor_x;
	size_t cursor_y;

	std::string row;
	size_t num_rows;
};



int main() {
	Kilo kilo{};

	kilo.run();

	return 0;
}
