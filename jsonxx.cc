// -*- mode: c++; c-basic-offset: 4; -*-

// Author: Hong Jiang <hong@hjiang.net>
// Contributors:
//   Sean Middleditch <sean@middleditch.us>
//   rlyeh <https://github.com/r-lyeh>

#include "jsonxx.h"

#include <cctype>
#include <cassert>
#include <iostream>
#include <iomanip>
#include <sstream>
#include <vector>
#include <limits>
#include <mutex>
#include <math.h>
#include <errno.h>
#include <stdlib.h>
#if defined(__APPLE__)
#include <xlocale.h>
#endif

// Snippet that creates an assertion function that works both in DEBUG & RELEASE mode.
// JSONXX_ASSERT(...) macro will redirect to this. assert() macro is kept untouched.
#if defined(NDEBUG) || defined(_NDEBUG)
#   define JSONXX_REENABLE_NDEBUG
#   undef  NDEBUG
#   undef _NDEBUG
#endif
#include <stdio.h>
#include <cassert>
void jsonxx::assertion( const char *file, int line, const char *expression, bool result ) {
    if( !result ) {
        fprintf( stderr, "[JSONXX] expression '%s' failed at %s:%d -> ", expression, file, line );
        assert( 0 );
    }
}
#if defined(JSONXX_REENABLE_NDEBUG)
#   define  NDEBUG
#   define _NDEBUG
#endif
#include <cassert>

namespace jsonxx {

//static_assert( sizeof(unsigned long long) < sizeof(long double), "'long double' cannot hold 64bit values in this compiler :(");

bool match(const char* pattern, std::istream& input);
bool parse_array(std::istream& input, Array& array);
bool parse_bool(std::istream& input, Boolean& value);
bool parse_comment(std::istream &input);
bool parse_null(std::istream& input);
bool parse_number(std::istream& input, Number& value);
bool parse_number_inf(std::istream& input, Number& value, std::streampos rollback);
bool parse_object(std::istream& input, Object& object);
bool parse_string(std::istream& input, String& value);
bool parse_identifier(std::istream& input, String& value);
bool parse_value(std::istream& input, Value& value);

namespace {

typedef std::char_traits<char> traits;

// Inline equivalents of libc++'s istream members (gcount aside); the library calls dominate parse time.
#if defined(_LIBCPP_VERSION)

inline bool sentry_ok(std::istream& input) {
    if (input.good()) {
        if (input.tie())
            input.tie()->flush();
        return true;
    }
    input.setstate(std::ios_base::failbit);
    return false;
}

inline int get_char(std::istream& input) {
    if (!sentry_ok(input))
        return traits::eof();
    int c = input.rdbuf()->sbumpc();
    if (c == traits::eof())
        input.setstate(std::ios_base::failbit | std::ios_base::eofbit);
    return c;
}

inline int peek_char(std::istream& input) {
    if (!sentry_ok(input))
        return traits::eof();
    int c = input.rdbuf()->sgetc();
    if (c == traits::eof())
        input.setstate(std::ios_base::eofbit);
    return c;
}

inline void putback_char(std::istream& input, char ch) {
    input.clear(input.rdstate() & ~std::ios_base::eofbit);
    if (sentry_ok(input) && input.rdbuf()->sputbackc(ch) == traits::eof())
        input.setstate(std::ios_base::badbit);
}

inline void unget_char(std::istream& input) {
    input.clear(input.rdstate() & ~std::ios_base::eofbit);
    if (sentry_ok(input) && input.rdbuf()->sungetc() == traits::eof())
        input.setstate(std::ios_base::badbit);
}

// Stream already found to use the classic locale by an enclosing parse; getloc() is costly per call.
thread_local const std::istream* t_classic_stream = nullptr;

// Another locale may change what counts as space or how numbers read.
inline bool has_classic_locale(std::istream& input) {
    return &input == t_classic_stream || input.getloc() == std::locale::classic();
}

class ClassicLocaleScope {
public:
    explicit ClassicLocaleScope(std::istream& input) : previous_(t_classic_stream) {
        if (previous_ != &input && has_classic_locale(input))
            t_classic_stream = &input;
    }
    ~ClassicLocaleScope() {
        t_classic_stream = previous_;
    }
    ClassicLocaleScope(const ClassicLocaleScope&) = delete;
    ClassicLocaleScope& operator=(const ClassicLocaleScope&) = delete;

private:
    const std::istream* previous_;
};

inline bool is_classic_space(int c) {
    return c == ' ' || (c >= '\t' && c <= '\r');
}

inline void skip_ws(std::istream& input) {
    if (!has_classic_locale(input)) {
        input >> std::ws;
        return;
    }
    if (!sentry_ok(input))
        return;
    std::streambuf* buf = input.rdbuf();
    for (;;) {
        int c = buf->sgetc();
        if (c == traits::eof()) {
            input.setstate(std::ios_base::eofbit);
            return;
        }
        if (!is_classic_space(c))
            return;
        buf->sbumpc();
    }
}

#else

inline int get_char(std::istream& input) { return input.get(); }
inline int peek_char(std::istream& input) { return input.peek(); }
inline void putback_char(std::istream& input, char ch) { input.putback(ch); }
inline void unget_char(std::istream& input) { input.unget(); }
inline void skip_ws(std::istream& input) { input >> std::ws; }

struct ClassicLocaleScope {
    explicit ClassicLocaleScope(std::istream&) {}
};

#endif

// Batches appends; std::string::push_back is an out-of-line call per character.
class StringAppender {
public:
    explicit StringAppender(String& value) : value_(value) {}
    void push_back(char ch) {
        if (length_ == sizeof(buffer_))
            flush();
        buffer_[length_++] = ch;
    }
    void flush() {
        value_.append(buffer_, length_);
        length_ = 0;
    }

private:
    String& value_;
    char buffer_[256];
    size_t length_ = 0;
};

inline void get_char(std::istream& input, char& ch) {
    int c = get_char(input);
    if (c != traits::eof())
        ch = traits::to_char_type(c);
}

enum class FastNumber { Parsed, NotANumber, Fallback };

#if defined(_LIBCPP_VERSION) && defined(__APPLE__)

inline bool is_digit(int c) {
    return c >= '0' && c <= '9';
}

// Characters that num_get may take as part of a number in any libc++ version.
inline bool is_number_char(int c) {
    return is_digit(c) || c == '.' || c == '+' || c == '-' ||
        (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') ||
        c == 'x' || c == 'X' || c == 'p' || c == 'P' ||
        c == 'i' || c == 'I' || c == 'n' || c == 'N';
}

// Hex, inf/nan, overflow and other odd input fall back to `>>`, whose result varies across libc++ versions.
FastNumber parse_number_fast(std::istream& input, Number& value, std::streampos rollback) {
    if (rollback == std::streampos(-1) || !input.good() || !has_classic_locale(input))
        return FastNumber::Fallback;
    if (input.tie())
        input.tie()->flush();

    std::streambuf* buf = input.rdbuf();
    int c = buf->sgetc();
    if (c == traits::eof())
        return FastNumber::Fallback;
    if (!is_number_char(c))
        return FastNumber::NotANumber;
    if (c == 'n' || c == 'N' || c == 'i' || c == 'I') {
        // Only "nan" and "inf" can read as numbers, and only in some versions.
        const int next = buf->snextc();
        if (buf->sungetc() == traits::eof()) {
            input.seekg(rollback);
            return FastNumber::Fallback;
        }
        const bool maybe_special = (c == 'n' || c == 'N') ? (next == 'a' || next == 'A') : (next == 'n' || next == 'N');
        return maybe_special ? FastNumber::Fallback : FastNumber::NotANumber;
    }
    if (!is_digit(c) && c != '-' && c != '+' && c != '.')
        return FastNumber::NotANumber;

    char text[128];
    size_t length = 0;
    size_t mantissa_digits = 0;
    const size_t max_length = sizeof(text) - 1;
    auto take = [&]() {
        text[length++] = traits::to_char_type(c);
        buf->sbumpc();
        c = buf->sgetc();
    };
    auto take_digits = [&]() {
        size_t count = 0;
        while (is_digit(c) && length < max_length) {
            take();
            ++count;
        }
        return count;
    };

    bool ok = true;
    if (c == '-' || c == '+')
        take();
    mantissa_digits += take_digits();
    if (c == '.' && length < max_length) {
        take();
        mantissa_digits += take_digits();
    }
    if (mantissa_digits == 0) {
        ok = false;
    } else if ((c == 'e' || c == 'E') && length < max_length) {
        take();
        if ((c == '-' || c == '+') && length < max_length)
            take();
        ok = take_digits() > 0;
    }
    if (ok && (length >= max_length || is_number_char(c)))
        ok = false;

    if (ok) {
        text[length] = '\0';
        const int saved_errno = errno;
        errno = 0;
        char* end = nullptr;
        const Number parsed = strtold_l(text, &end, (locale_t)0);
        const int conversion_errno = errno;
        errno = saved_errno;
        if (end == text + length && conversion_errno == 0) {
            value = parsed;
            if (c == traits::eof())
                input.setstate(std::ios_base::eofbit);
            return FastNumber::Parsed;
        }
    }

    input.seekg(rollback);
    return FastNumber::Fallback;
}

#else

inline FastNumber parse_number_fast(std::istream&, Number&, std::streampos) {
    return FastNumber::Fallback;
}

#endif

}  // namespace

// Try to consume characters from the input stream and match the
// pattern string.
bool match(const char* pattern, std::istream& input) {
    skip_ws(input);
    const char* cur(pattern);
    char ch(0);
    while(input && !input.eof() && *cur != 0) {
        get_char(input, ch);
        if (ch != *cur) {
            putback_char(input, ch);
            if( parse_comment(input) )
                continue;
            while (cur > pattern) {
                cur--;
                putback_char(input, *cur);
            }
            return false;
        } else {
            cur++;
        }
    }
    return *cur == 0;
}

bool parse_string(std::istream& input, String& value) {
    char ch = '\0', delimiter = '"';
    if (!match("\"", input))  {
        if (Parser == Strict) {
            return false;
        }
        delimiter = '\'';
        if (peek_char(input) != delimiter) {
            return false;
        }
        get_char(input, ch);
    }
    StringAppender out(value);
    while(!input.eof() && input.good()) {
        get_char(input, ch);
        if (ch == delimiter) {
            break;
        }
        if (ch == '\\') {
            get_char(input, ch);
            switch(ch) {
                case '\\':
                case '/':
                    out.push_back(ch);
                    break;
                case 'b':
                    out.push_back('\b');
                    break;
                case 'f':
                    out.push_back('\f');
                    break;
                case 'n':
                    out.push_back('\n');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                case 'u': {
                        int i;
                        std::stringstream ss;
                        for( i = 0; (!input.eof() && input.good()) && i < 4; ++i ) {
                            get_char(input, ch);
                            ss << std::hex << ch;
                        }
                        if( input.good() && (ss >> i) )
                            out.push_back(i);
                    }
                    break;
                default:
                    if (ch != delimiter) {
                        out.push_back('\\');
                        out.push_back(ch);
                    } else out.push_back(ch);
                    break;
            }
        } else {
            out.push_back(ch);
        }
    }
    out.flush();
    if (input && ch == delimiter) {
        return true;
    } else {
        return false;
    }
}

bool parse_identifier(std::istream& input, String& value) {
    skip_ws(input);

    char ch = '\0', delimiter = ':';
    bool first = true;

    while(!input.eof() && input.good()) {
        get_char(input, ch);

        if (ch == delimiter) {
            unget_char(input);
            break;
        }

        if(first) {
            if ((ch != '_' && ch != '$') &&
                    (ch < 'a' || ch > 'z') &&
                    (ch < 'A' || ch > 'Z')) {
                return false;
            }
            first = false;
        }
        if(ch == '_' || ch == '$' ||
            (ch >= 'a' && ch <= 'z') ||
            (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9')) {
            value.push_back(ch);            
        }
        else if(ch == '\t' || ch == ' ') {
            skip_ws(input);
        }
    }
    if (input && ch == delimiter) {
        return true;
    } else {
        return false;
    }
}

bool parse_number(std::istream& input, Number& value) {
    skip_ws(input);
    std::streampos rollback = input.tellg();
    switch (parse_number_fast(input, value, rollback)) {
        case FastNumber::NotANumber:
            value = 0;  // as the failed `input >> value` would leave it
            return false;
        case FastNumber::Parsed:
            break;
        case FastNumber::Fallback:
            input >> value;
            break;
    }
    if (input.fail()) {
        if (parse_number_inf(input, value, rollback)) {
            return true;
        }

        input.clear();
        input.seekg(rollback);
        return false;
    }

#if JSONXX_HANDLE_INFINITY
    if (value >= MaxNumberRange) {
        value = std::numeric_limits<Number>::infinity();
    }
    else if (value <= MinNumberRange) {
        value = -std::numeric_limits<Number>::infinity();
    }
#endif
    return true;
}

bool parse_number_inf(std::istream& input, Number& value, std::streampos rollback) {
    input.clear();
    input.seekg(rollback);

    switch (input.peek()) {
        case '-':
            input.get();
            value = -std::numeric_limits<Number>::infinity();
            break;
        case '+':
        case '0'...'9':
            input.get();
            value = std::numeric_limits<Number>::infinity();
            break;
        default:
            return false;
    }

    int ch;
    do {
        ch = input.get();
    } while (isdigit(ch));

    if (ch != 'E' && ch != 'e') {
        return false;
    }

    int exponent;
    input >> exponent;
    return !input.fail();
}

bool parse_bool(std::istream& input, Boolean& value) {
    if (match("true", input))  {
        value = true;
        return true;
    }
    if (match("false", input)) {
        value = false;
        return true;
    }
    return false;
}

bool parse_null(std::istream& input) {
    if (match("null", input))  {
        return true;
    }
    if (Parser == Strict) {
        return false;
    }
    return (peek_char(input)==',');
}

bool parse_array(std::istream& input, Array& array) {
    return array.parse(input);
}

bool parse_object(std::istream& input, Object& object) {
    return object.parse(input);
}

bool parse_comment(std::istream &input) {
    if( Parser == Permissive )
    if( !input.eof() && peek_char(input) == '/' )
    {
        char ch0(0);
        get_char(input, ch0);

        if( !input.eof() )
        {
            char ch1(0);
            get_char(input, ch1);

            if( ch0 == '/' && ch1 == '/' )
            {
                // trim chars till \r or \n
                for( char ch(0); !input.eof() && (peek_char(input) != '\r' && peek_char(input) != '\n'); )
                    get_char(input, ch);

                // consume spaces, tabs, \r or \n, in case no eof is found
                if( !input.eof() )
                    skip_ws(input);
                return true;
            }

            unget_char(input);
            input.clear();
        }

        unget_char(input);
        input.clear();
    }

    return false;
}

bool parse_value(std::istream& input, Value& value) {
    return value.parse(input);
}


Object::Object() : value_map_() {}

Object::~Object() {
    reset();
}

bool Object::parse(std::istream& input, Object& object) {
    ClassicLocaleScope locale_scope(input);
    object.reset();

    if (!match("{", input)) {
        return false;
    }
    if (match("}", input)) {
        return true;
    }

    do {
        std::string key;
        if(UnquotedKeys == Enabled) {
            if (!parse_identifier(input, key)) {
                if (Parser == Permissive) {
                    if (peek_char(input) == '}')
                        break;
                }
                return false;
            }
        }
        else {
            if (!parse_string(input, key)) {
                if (Parser == Permissive) {
                    if (peek_char(input) == '}')
                        break;
                }
                return false;
            }
        }
        if (!match(":", input)) {
            return false;
        }
        Value* v = new Value();
        if (!parse_value(input, *v)) {
            delete v;
            break;
        }
        object.value_map_[key] = v;
    } while (match(",", input));


    if (!match("}", input)) {
        return false;
    }

    return true;
}

Value::Value() : type_(INVALID_) {}

void Value::reset() {
    if (type_ == STRING_) {
        delete string_value_;
        string_value_ = 0;
    }
    else if (type_ == OBJECT_) {
        delete object_value_;
        object_value_ = 0;
    }
    else if (type_ == ARRAY_) {
        delete array_value_;
        array_value_ = 0;
    }
}

bool Value::parse(std::istream& input, Value& value) {
    ClassicLocaleScope locale_scope(input);
    value.reset();

    std::string string_value;
    if (parse_string(input, string_value)) {
        value.string_value_ = new std::string();
        value.string_value_->swap(string_value);
        value.type_ = STRING_;
        return true;
    }
    if (parse_number(input, value.number_value_)) {
        value.type_ = NUMBER_;
        return true;
    }

    if (parse_bool(input, value.bool_value_)) {
        value.type_ = BOOL_;
        return true;
    }
    if (parse_null(input)) {
        value.type_ = NULL_;
        return true;
    }
    if (peek_char(input) == '[') {
        value.array_value_ = new Array();
        if (parse_array(input, *value.array_value_)) {
            value.type_ = ARRAY_;
            return true;
        }
        delete value.array_value_;
    }
    value.object_value_ = new Object();
    if (parse_object(input, *value.object_value_)) {
        value.type_ = OBJECT_;
        return true;
    }
    delete value.object_value_;
    return false;
}

Array::Array() : values_() {}

Array::~Array() {
    reset();
}

bool Array::parse(std::istream& input, Array& array) {
    ClassicLocaleScope locale_scope(input);
    array.reset();

    if (!match("[", input)) {
        return false;
    }
    if (match("]", input)) {
        return true;
    }

    do {
        Value* v = new Value();
        if (!parse_value(input, *v)) {
            delete v;
            break;
        }
        array.values_.push_back(v);
    } while (match(",", input));

    if (!match("]", input)) {
        return false;
    }
    return true;
}

static std::ostream& stream_string(std::ostream& stream,
                                   const std::string& string) {
    stream << '"';
    for (std::string::const_iterator i = string.begin(),
                 e = string.end(); i != e; ++i) {
        switch (*i) {
            case '"':
                stream << "\\\"";
                break;
            case '\\':
                stream << "\\\\";
                break;
            case '/':
                stream << "\\/";
                break;
            case '\b':
                stream << "\\b";
                break;
            case '\f':
                stream << "\\f";
                break;
            case '\n':
                stream << "\\n";
                break;
            case '\r':
                stream << "\\r";
                break;
            case '\t':
                stream << "\\t";
                break;
            default:
                if (*i < 32) {
                    stream << "\\u" << std::hex << std::setw(4) <<
                            std::setfill('0') << static_cast<int>(*i) << std::dec <<
                            std::setw(0);
                } else {
                    stream << *i;
                }
        }
    }
    stream << '"';
    return stream;
}

}  // namespace jsonxx

std::ostream& operator<<(std::ostream& stream, const jsonxx::Value& v) {
    using namespace jsonxx;
    if (v.is<Number>()) {
        return stream << v.get<Number>();
    } else if (v.is<String>()) {
        return stream_string(stream, v.get<std::string>());
    } else if (v.is<Boolean>()) {
        if (v.get<Boolean>()) {
            return stream << "true";
        } else {
            return stream << "false";
        }
    } else if (v.is<Null>()) {
        return stream << "null";
    } else if (v.is<Object>()) {
        return stream << v.get<Object>();
    } else if (v.is<Array>()){
        return stream << v.get<Array>();
    }
    // Shouldn't reach here.
    return stream;
}

std::ostream& operator<<(std::ostream& stream, const jsonxx::Array& v) {
    stream << "[";
    jsonxx::Array::container::const_iterator
        it = v.values().begin(),
        end = v.values().end();
    while (it != end) {
        stream << *(*it);
        ++it;
        if (it != end) {
            stream << ", ";
        }
    }
    return stream << "]";
}

std::ostream& operator<<(std::ostream& stream, const jsonxx::Object& v) {
    stream << "{";
    jsonxx::Object::container::const_iterator
        it = v.kv_map().begin(),
        end = v.kv_map().end();
    while (it != end) {
        jsonxx::stream_string(stream, it->first);
        stream << ": " << *(it->second);
        ++it;
        if (it != end) {
            stream << ", ";
        }
    }
    return stream << "}";
}


namespace jsonxx {
namespace {

typedef unsigned char byte;

//template<bool quote>
std::string escape_string( const std::string &input, const bool quote = false ) {
    static std::string map[256];
    static std::once_flag once;
    std::call_once(once, []{
        // base
        for( int i = 0; i < 256; ++i ) {
            map[ i ] = std::string() + char(i);
        }
        // non-printable
        for( int i = 0; i < 32; ++i ) {
            std::stringstream str;
            str << "\\u" << std::hex << std::setw(4) << std::setfill('0') << i;
            map[ i ] = str.str();
        }
        // exceptions
        map[ byte('"') ] = "\\\"";
        map[ byte('\\') ] = "\\\\";
        map[ byte('/') ] = "\\/";
        map[ byte('\b') ] = "\\b";
        map[ byte('\f') ] = "\\f";
        map[ byte('\n') ] = "\\n";
        map[ byte('\r') ] = "\\r";
        map[ byte('\t') ] = "\\t";
    });
    
    std::string output;
    output.reserve( input.size() * 2 + 2 ); // worst scenario
    if( quote ) output += '"';
    for( std::string::const_iterator it = input.begin(), end = input.end(); it != end; ++it )
        output += map[ byte(*it) ];
    if( quote ) output += '"';
    return output;
}


namespace json {

    std::string remove_last_comma( const std::string &_input ) {
        std::string input( _input );
        size_t size = input.size();
        if( size > 2 ) {
            if( input[ size - 2 ] == ',' )
                input[ size - 2 ] = ' ';
            if( input[ size - 1 ] == ',' ) // compact case
                input.resize(size - 1);
        }
        return input;
    }

    std::string tag( unsigned format, unsigned depth, const std::string &name, const jsonxx::Value &t, PrintMode printMode, int floatPrecision = std::numeric_limits<double>::digits10 + 1) {
        std::stringstream ss;
        std::string tab(depth, '\t');
        std::string newLine("\n");
        std::string space(" ");

        switch (printMode) {
            case Compact:
                tab = "";
                newLine = "";
                space = "";
                break;
            case Pretty:
                break;
        }

        if( !name.empty() )
            ss << tab << '\"' << escape_string( name ) << '\"' << ':' << space;
        else
            ss << tab;

        switch( t.type_ )
        {
            default:
            case jsonxx::Value::NULL_:
                ss << "null";
                return ss.str() + "," + newLine;

            case jsonxx::Value::BOOL_:
                ss << ( t.bool_value_ ? "true" : "false" );
                return ss.str() + "," + newLine;

            case jsonxx::Value::ARRAY_:
                ss << "[" + newLine;
                for(Array::container::const_iterator it = t.array_value_->values().begin(),
                    end = t.array_value_->values().end(); it != end; ++it )
                  ss << tag( format, depth+1, std::string(), **it, printMode, floatPrecision );
                return remove_last_comma( ss.str() ) + tab + "]" "," + newLine;

            case jsonxx::Value::STRING_:
                ss << '\"' << escape_string( *t.string_value_ ) << '\"';
                return ss.str() + "," + newLine;

            case jsonxx::Value::OBJECT_:
                ss << "{" + newLine;
                for(Object::container::const_iterator it=t.object_value_->kv_map().begin(),
                    end = t.object_value_->kv_map().end(); it != end ; ++it)
                  ss << tag( format, depth+1, it->first, *it->second, printMode, floatPrecision);
                return remove_last_comma( ss.str() ) + tab + "}" "," + newLine;

            case jsonxx::Value::NUMBER_:
                if (isfinite(t.number_value_)) {
                    // max precision
                    ss << std::setprecision(floatPrecision);
                    ss << t.number_value_;
                }
#if JSONXX_HANDLE_INFINITY
                else if (t.number_value_ > MaxNumberRange) {
                    ss << InfinityRepresentation;
                }
                else if (t.number_value_ < MinNumberRange) {
                    ss << '-' << InfinityRepresentation;
                }
#endif
                else {
                    JSONXX_WARN( "No JSONXX support for number value " << t.number_value_ );
                    ss << "null"; // NaN or other stuff we cannot represent
                }
                return ss.str() + "," + newLine;
        }
    }
} // namespace jsonxx::anon::json

namespace xml {

std::string escape_attrib( const std::string &input ) {
    static std::string map[256];
    static std::once_flag once;
    std::call_once(once, [] {
        for( int i = 0; i < 256; ++i )
            map[ i ] = "_";
        for( int i = int('a'); i <= int('z'); ++i )
            map[ i ] = std::string() + char(i);
        for( int i = int('A'); i <= int('Z'); ++i )
            map[ i ] = std::string() + char(i);
        for( int i = int('0'); i <= int('9'); ++i )
            map[ i ] = std::string() + char(i);
    });
    
    std::string output;
    output.reserve( input.size() ); // worst scenario
    for( std::string::const_iterator it = input.begin(), end = input.end(); it != end; ++it )
        output += map[ byte(*it) ];
    return output;
}

std::string escape_tag( const std::string &input, unsigned format ) {
    static std::string map[256];
    static std::once_flag once;
    std::call_once(once, [=] {
        for( int i = 0; i < 256; ++i )
            map[ i ] = std::string() + char(i);
        map[ byte('<') ] = "&lt;";
        map[ byte('>') ] = "&gt;";
        
        switch( format )
        {
            default:
                break;
                
            case jsonxx::JXML:
            case jsonxx::JXMLex:
            case jsonxx::JSONx:
            case jsonxx::TaggedXML:
                map[ byte('&') ] = "&amp;";
                break;
        }
    });

    std::string output;
    output.reserve( input.size() * 5 ); // worst scenario
    for( std::string::const_iterator it = input.begin(), end = input.end(); it != end; ++it )
        output += map[ byte(*it) ];
    return output;
}

std::string open_tag( unsigned format, char type, const std::string &name, const std::string &attr = std::string(), const std::string &text = std::string() ) {
    std::string tagname;
    switch( format )
    {
        default:
            return std::string();

        case jsonxx::JXML:
            if( name.empty() )
                tagname = std::string("j son=\"") + type + '\"';
            else
                tagname = std::string("j son=\"") + type + ':' + escape_string(name) + '\"';
            break;

        case jsonxx::JXMLex:
            if( name.empty() )
                tagname = std::string("j son=\"") + type + '\"';
            else
                tagname = std::string("j son=\"") + type + ':' + escape_string(name) + "\" " + escape_attrib(name) + "=\"" + escape_string(text) + "\"";
            break;

        case jsonxx::JSONx:
            if( !name.empty() )
                tagname = std::string(" name=\"") + escape_string(name) + "\"";
            switch( type ) {
                default:
                case '0': tagname = "json:null" + tagname; break;
                case 'b': tagname = "json:boolean" + tagname; break;
                case 'a': tagname = "json:array" + tagname; break;
                case 's': tagname = "json:string" + tagname; break;
                case 'o': tagname = "json:object" + tagname; break;
                case 'n': tagname = "json:number" + tagname; break;
            }
            break;

        case jsonxx::TaggedXML: // @TheMadButcher
            if( !name.empty() )
                tagname = escape_attrib(name);
            else
                tagname = "JsonItem";
            switch( type ) {
                default:
                case '0': tagname += " type=\"json:null\""; break;
                case 'b': tagname += " type=\"json:boolean\""; break;
                case 'a': tagname += " type=\"json:array\""; break;
                case 's': tagname += " type=\"json:string\""; break;
                case 'o': tagname += " type=\"json:object\""; break;
                case 'n': tagname += " type=\"json:number\""; break;
            }

            if( !name.empty() )
                tagname += std::string(" name=\"") + escape_string(name) + "\"";

            break;
    }

    return std::string("<") + tagname + attr + ">";
}

std::string close_tag( unsigned format, char type, const std::string &name ) {
    switch( format )
    {
        default:
            return std::string();

        case jsonxx::JXML:
        case jsonxx::JXMLex:
            return "</j>";

        case jsonxx::JSONx:
            switch( type ) {
                default:
                case '0': return "</json:null>";
                case 'b': return "</json:boolean>";
                case 'a': return "</json:array>";
                case 'o': return "</json:object>";
                case 's': return "</json:string>";
                case 'n': return "</json:number>";
            }
            break;

        case jsonxx::TaggedXML: // @TheMadButcher
            if( !name.empty() )
                return "</"+escape_attrib(name)+">";
            else
                return "</JsonItem>";
    }
}

std::string tag( unsigned format, unsigned depth, const std::string &name, const jsonxx::Value &t, const std::string &attr = std::string(), int floatPrecision = std::numeric_limits<double>::digits10 + 1) {
    std::stringstream ss;
    const std::string tab(depth, '\t');

    switch( t.type_ )
    {
        default:
        case jsonxx::Value::NULL_:
            return tab + open_tag( format, '0', name, " /" ) + '\n';

        case jsonxx::Value::BOOL_:
            ss << ( t.bool_value_ ? "true" : "false" );
            return tab + open_tag( format, 'b', name, std::string(), format == jsonxx::JXMLex ? ss.str() : std::string() )
                       + ss.str()
                       + close_tag( format, 'b', name ) + '\n';

        case jsonxx::Value::ARRAY_:
            for(Array::container::const_iterator it = t.array_value_->values().begin(),
                end = t.array_value_->values().end(); it != end; ++it )
              ss << tag( format, depth+1, std::string(), **it, std::string(), floatPrecision );
            return tab + open_tag( format, 'a', name, attr ) + '\n'
                       + ss.str()
                 + tab + close_tag( format, 'a', name ) + '\n';

        case jsonxx::Value::STRING_:
            ss << escape_tag( *t.string_value_, format );
            return tab + open_tag( format, 's', name, std::string(), format == jsonxx::JXMLex ? ss.str() : std::string() )
                       + ss.str()
                       + close_tag( format, 's', name ) + '\n';

        case jsonxx::Value::OBJECT_:
            for(Object::container::const_iterator it=t.object_value_->kv_map().begin(),
                end = t.object_value_->kv_map().end(); it != end ; ++it)
              ss << tag( format, depth+1, it->first, *it->second, std::string(), floatPrecision );
            return tab + open_tag( format, 'o', name, attr ) + '\n'
                       + ss.str()
                 + tab + close_tag( format, 'o', name ) + '\n';

        case jsonxx::Value::NUMBER_:
            // max precision
            ss << std::setprecision(floatPrecision);
            ss << t.number_value_;
            return tab + open_tag( format, 'n', name, std::string(), format == jsonxx::JXMLex ? ss.str() : std::string() )
                       + ss.str()
                       + close_tag( format, 'n', name ) + '\n';
    }
}

// order here matches jsonxx::Format enum
const char *defheader[] = {
    "",

    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         JSONXX_XML_TAG "\n",

    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         JSONXX_XML_TAG "\n",

    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         JSONXX_XML_TAG "\n",

    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         JSONXX_XML_TAG "\n"
};

// order here matches jsonxx::Format enum
const char *defrootattrib[] = {
    "",

    " xsi:schemaLocation=\"http://www.datapower.com/schemas/json jsonx.xsd\""
        " xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\""
        " xmlns:json=\"http://www.ibm.com/xmlns/prod/2009/jsonx\"",

    "",

    "",

    ""
};

} // namespace jsonxx::anon::xml

} // namespace jsonxx::anon

std::string Object::json(PrintMode printMode, int floatPrecision) const {
    using namespace json;

    jsonxx::Value v;
    v.object_value_ = const_cast<jsonxx::Object*>(this);
    v.type_ = jsonxx::Value::OBJECT_;

    std::string result = tag( jsonxx::JSON, 0, std::string(), v, printMode, floatPrecision );

    v.object_value_ = 0;
    return remove_last_comma( result );
}

std::string Object::xml( unsigned format, const std::string &header, const std::string &attrib, int floatPrecision ) const {
    using namespace xml;
    JSONXX_ASSERT( format == jsonxx::JSONx || format == jsonxx::JXML || format == jsonxx::JXMLex || format == jsonxx::TaggedXML );

    jsonxx::Value v;
    v.object_value_ = const_cast<jsonxx::Object*>(this);
    v.type_ = jsonxx::Value::OBJECT_;

    std::string result = tag( format, 0, std::string(), v, attrib.empty() ? std::string(defrootattrib[format]) : attrib, floatPrecision );

    v.object_value_ = 0;
    return ( header.empty() ? std::string(defheader[format]) : header ) + result;
}

std::string Array::json(PrintMode printMode, int floatPrecision) const {
    using namespace json;

    jsonxx::Value v;
    v.array_value_ = const_cast<jsonxx::Array*>(this);
    v.type_ = jsonxx::Value::ARRAY_;

    std::string result = tag( jsonxx::JSON, 0, std::string(), v, printMode, floatPrecision);

    v.array_value_ = 0;
    return remove_last_comma( result );
}

std::string Array::xml( unsigned format, const std::string &header, const std::string &attrib, int floatPrecision ) const {
    using namespace xml;
    JSONXX_ASSERT( format == jsonxx::JSONx || format == jsonxx::JXML || format == jsonxx::JXMLex || format == jsonxx::TaggedXML );

    jsonxx::Value v;
    v.array_value_ = const_cast<jsonxx::Array*>(this);
    v.type_ = jsonxx::Value::ARRAY_;

    std::string result = tag( format, 0, std::string(), v, attrib.empty() ? std::string(defrootattrib[format]) : attrib, floatPrecision );

    v.array_value_ = 0;
    return ( header.empty() ? std::string(defheader[format]) : header ) + result;
}

bool validate( std::istream &input ) {

    // trim non-printable chars
    for( char ch(0); !input.eof() && input.peek() <= 32; )
        input.get(ch);

    // validate json
    if( input.peek() == '{' )
    {
        jsonxx::Object o;
        if( parse_object( input, o ) )
            return true;
    }
    else
    if( input.peek() == '[' )
    {
        jsonxx::Array a;
        if( parse_array( input, a ) )
            return true;
    }

    // bad json input
    return false;
}

bool validate( const std::string &input ) {
    std::istringstream is( input );
    return jsonxx::validate( is );
}

std::string reformat( std::istream &input ) {

    // trim non-printable chars
    for( char ch(0); !input.eof() && input.peek() <= 32; )
        input.get(ch);

    // validate json
    if( input.peek() == '{' )
    {
        jsonxx::Object o;
        if( parse_object( input, o ) )
            return o.json();
    }
    else
    if( input.peek() == '[' )
    {
        jsonxx::Array a;
        if( parse_array( input, a ) )
            return a.json();
    }

    // bad json input
    return std::string();
}

std::string reformat( const std::string &input ) {
    std::istringstream is( input );
    return jsonxx::reformat( is );
}

std::string xml( std::istream &input, unsigned format ) {
    using namespace xml;
    JSONXX_ASSERT( format == jsonxx::JSONx || format == jsonxx::JXML || format == jsonxx::JXMLex || format == jsonxx::TaggedXML );

    // trim non-printable chars
    for( char ch(0); !input.eof() && input.peek() <= 32; )
        input.get(ch);

    // validate json, then transform
    if( input.peek() == '{' )
    {
        jsonxx::Object o;
        if( parse_object( input, o ) )
            return o.xml(format);
    }
    else
    if( input.peek() == '[' )
    {
        jsonxx::Array a;
        if( parse_array( input, a ) )
            return a.xml(format);
    }

    // bad json, return empty xml
    return defheader[format];
}

std::string xml( const std::string &input, unsigned format ) {
    std::istringstream is( input );
    return jsonxx::xml( is, format );
}


Object::Object(const Object &other) {
  import(other);
}
Object::Object(const std::string &key, const Value &value) {
  import(key,value);
}
void Object::import( const Object &other ) {
  odd.clear();
  if (this != &other) {
    // default
    container::const_iterator
        it = other.value_map_.begin(),
        end = other.value_map_.end();
    for (/**/ ; it != end ; ++it) {
      container::iterator found = value_map_.find(it->first);
      if( found != value_map_.end() ) {
        delete found->second;
      }
      value_map_[ it->first ] = new Value( *it->second );
    }
  } else {
    // recursion is supported here
    import( Object(*this) );
  }
}
void Object::import( const std::string &key, const Value &value ) {
  odd.clear();
  container::iterator found = value_map_.find(key);
  if( found != value_map_.end() ) {
    delete found->second;
  }
  value_map_[ key ] = new Value( value );
}
Object &Object::operator=(const Object &other) {
  odd.clear();
  if (this != &other) {
    reset();
    import(other);
  }
  return *this;
}
Object &Object::operator<<(const Value &value) {
  if (odd.empty()) {
    odd = value.get<String>();
  } else {
    import( Object(odd, value) );
    odd.clear();
  }
  return *this;
}
Object &Object::operator<<(const Object &value) {
  import( std::string(odd),value);
  odd.clear();
  return *this;
}
size_t Object::size() const {
  return value_map_.size();
}
bool Object::empty() const {
  return value_map_.size() == 0;
}
const std::map<std::string, Value*> &Object::kv_map() const {
  return value_map_;
}
std::string Object::write( unsigned format ) const {
  return format == JSON ? json() : xml(format);
}
void Object::reset() {
  container::iterator i;
  for (i = value_map_.begin(); i != value_map_.end(); ++i) {
    delete i->second;
  }
  value_map_.clear();
}
bool Object::parse(std::istream &input) {
  return parse(input,*this);
}
bool Object::parse(const std::string &input) {
  std::istringstream is( input );
  return parse(is,*this);
}


Array::Array(const Array &other) {
  import(other);
}
Array::Array(const Value &value) {
  import(value);
}
void Array::import(const Array &other) {
  if (this != &other) {
    // default
    container::const_iterator
        it = other.values_.begin(),
        end = other.values_.end();
    for (/**/ ; it != end; ++it) {
      values_.push_back( new Value(**it) );
    }
  } else {
    // recursion is supported here
    import( Array(*this) );
  }
}
void Array::import(const Value &value) {
  values_.push_back( new Value(value) );
}
size_t Array::size() const {
  return values_.size();
}
bool Array::empty() const {
  return values_.size() == 0;
}
void Array::reset() {
  for (container::iterator i = values_.begin(); i != values_.end(); ++i) {
    delete *i;
  }
  values_.clear();
}
bool Array::parse(std::istream &input) {
  return parse(input,*this);
}
bool Array::parse(const std::string &input) {
  std::istringstream is(input);
  return parse(is,*this);
}
Array &Array::operator<<(const Array &other) {
  import(other);
  return *this;
}
Array &Array::operator<<(const Value &value) {
  import(value);
  return *this;
}
Array &Array::operator=(const Array &other) {
  if( this != &other ) {
    reset();
    import(other);
  }
  return *this;
}
Array &Array::operator=(const Value &value) {
  reset();
  import(value);
  return *this;
}

Value::Value(const Value &other) : type_(INVALID_) {
  import( other );
}
bool Value::empty() const {
  if( type_ == INVALID_ ) return true;
  if( type_ == STRING_ && string_value_ == 0 ) return true;
  if( type_ == ARRAY_ && array_value_ == 0 ) return true;
  if( type_ == OBJECT_ && object_value_ == 0 ) return true;
  return false;
}
bool Value::parse(std::istream &input) {
  return parse(input,*this);
}
bool Value::parse(const std::string &input) {
  std::istringstream is( input );
  return parse(is,*this);
}

}  // namespace jsonxx
