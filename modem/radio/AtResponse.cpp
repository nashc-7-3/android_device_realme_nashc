/*
 * Copyright (C) 2025 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define FAILURE_DEBUG_PREFIX "AtResponse"

#include <algorithm>
#include <charconv>
#include <numeric>
#include <string>
#include <string_view>

#include "atCmds.h"
#include "AtResponse.h"
#include "Parser.h"
#include "debug.h"
#include "hexbin.h"

namespace aidl {
namespace android {
namespace hardware {
namespace radio {
namespace implementation {
using namespace std::literals;

namespace {
constexpr char kCR = '\r';
constexpr std::string_view krOKr = "\rOK\r"sv;

struct ValueParser {
    std::string_view cmd;
    AtResponsePtr (*parse)(std::string_view str);
    bool multiline;
};

struct CmdIdVisitor {
    std::string_view operator()(const AtResponse::OK&) const {
        return "OK"sv;
    }

    std::string_view operator()(const AtResponse::ERROR&) const {
        return "ERROR"sv;
    }

    std::string_view operator()(const AtResponse::RING&) const {
        return "RING"sv;
    }

    std::string_view operator()(const AtResponse::SmsPrompt&) const {
        return "SmsPrompt"sv;
    }

    std::string_view operator()(const AtResponse::ParseError&) const {
        return "ParseError"sv;
    }

    std::string_view operator()(const std::string&) const {
        return "string"sv;
    }

    template <class T> std::string_view operator()(const T&) const {
        return T::id();
    }
};

std::string_view ltrim(std::string_view s) {
    while (!s.empty()) {
        if (s.front() <= 0x20) {
            s.remove_prefix(1);
        } else {
            break;
        }
    }
    return s;
}

std::string toString(std::string_view s) {
    return std::string(s.data(), s.size());
}

AtResponse::ParseResult parseCmds(const std::string_view str,
                                  const ValueParser* vp,
                                  const ValueParser* const vpEnd) {
    const std::string_view str1 = str.substr(1);  // skip + or %
    if (str1.empty()) {
        return { 0, nullptr };
    }

    bool maybeIncomplete = false;
    for (; vp != vpEnd; ++vp) {
        const std::string_view& cmd = vp->cmd;

        if (str1.starts_with(cmd.substr(0, str1.size()))) {
            size_t skipSize;
            std::string_view payload;

            if (str1.size() <= cmd.size()) {
                maybeIncomplete = true;
                continue;
            } else if (str1[cmd.size()] == ':') {
                skipSize = 1 + cmd.size() + 1; // `+CMD:`
            } else if (str1[cmd.size()] == '\r') {
                skipSize = 1 + cmd.size(); // `+CMD`
            } else {
                continue;
            }

            int consumed;

            if (vp->multiline) {
                const size_t searchFrom = (skipSize > 0) ? (skipSize - 1) : 0;
                const size_t okPos = str.find(krOKr, searchFrom);
                size_t errPos = str.find("\rERROR\r"sv, searchFrom);
                for (const std::string_view marker : { "\r+CME ERROR:"sv, "\r+CMS ERROR:"sv }) {
                    const size_t pos = str.find(marker, searchFrom);
                    if (pos != str.npos && str.find(kCR, pos + marker.size()) != str.npos &&
                        (errPos == str.npos || pos < errPos)) {
                        errPos = pos;
                    }
                }
                if (errPos != str.npos && (okPos == str.npos || errPos < okPos)) {
                    // Multiline command aborted with ERROR/+CME ERROR; drop broken lines
                    // up to '\r' so the parser emits the trailing error token normally.
                    return { int(errPos + 1), nullptr };
                }
                if (okPos != str.npos) {
                    // keep '+CMD:' and add extra '\r' to keep lines consistent
                    payload = str.substr(0, okPos + 1);
                    consumed = okPos + krOKr.size();
                } else {
                    return { 0, nullptr };
                }
            } else {
                const size_t payloadEnd = str.find(kCR, skipSize);
                if (payloadEnd != str.npos) {
                    payload = ltrim(str.substr(skipSize, payloadEnd - skipSize));
                    consumed = payloadEnd + 1;
                } else {
                    return { 0, nullptr };
                }
            }

            return { consumed, (*vp->parse)(payload) };
        }
    }

    if (maybeIncomplete) {
        return { 0, nullptr };
    } else {
        const size_t cr = str.find(kCR);
        if (cr == str.npos) {
            return { 0, nullptr };
        }
        return { int(cr + 1), AtResponse::make(toString(str.substr(0, cr))) };
    }
}

std::string_view trimQuotes(std::string_view s) {
    s = ltrim(s);
    while (!s.empty() && s.back() <= 0x20) {
        s.remove_suffix(1);
    }
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s.remove_prefix(1);
        s.remove_suffix(1);
    }
    return s;
}

template <class RegT>
AtResponsePtr parseRegTokens(std::string_view str) {
    RegT reg;
    std::vector<std::string_view> rawTok;
    std::vector<std::string_view> tok;
    size_t pos = 0;
    while (pos <= str.size()) {
        size_t comma = str.find(',', pos);
        std::string_view piece = (comma == str.npos)
            ? ltrim(str.substr(pos))
            : ltrim(str.substr(pos, comma - pos));
        while (!piece.empty() && piece.back() <= 0x20) {
            piece.remove_suffix(1);
        }
        rawTok.push_back(piece);
        tok.push_back(trimQuotes(piece));
        if (comma == str.npos) {
            break;
        }
        pos = comma + 1;
    }
    if (tok.empty()) {
        return AtResponse::makeParseErrorFor<RegT>();
    }

    auto parseSmallDec = [](std::string_view raw, std::string_view stripped, int maxVal) {
        if (stripped.empty() || stripped.size() > 2 || (raw.size() >= 2 && raw.front() == '"')) {
            return -1;
        }
        int val = -1;
        auto [p, ec] = std::from_chars(stripped.begin(), stripped.end(), val, 10);
        if (ec != std::errc() || p != stripped.end() || val < 0 || val > maxVal) {
            return -1;
        }
        return val;
    };

    // Solicited replies carry <n>,<stat>[,...]; URCs carry <stat>[,<lac>,<ci>,...].
    // Check rawTok[1] rather than token count so 5-token +CGREG URCs (with <rac>)
    // and 4-token +CREG replies (without <AcT>) are never misindexed.
    size_t idx = 0;
    if (tok.size() == 2) {
        idx = 1;
    } else if (tok.size() >= 3) {
        const bool tok1IsStat = parseSmallDec(rawTok[1], tok[1], 10) >= 0;
        const bool tok0IsStatOnly = !tok1IsStat;
        idx = tok0IsStatOnly ? 0 : 1;
    }

    if (idx >= tok.size()) {
        return AtResponse::makeParseErrorFor<RegT>();
    }
    const int state = parseSmallDec(rawTok[idx], tok[idx], 10);
    if (state < 0) {
        return AtResponse::makeParseErrorFor<RegT>();
    }
    reg.state = static_cast<network::RegState>(state);
    if (tok.size() >= idx + 3) {
        std::from_chars(tok[idx + 1].begin(), tok[idx + 1].end(), reg.areaCode, 16);
        std::from_chars(tok[idx + 2].begin(), tok[idx + 2].end(), reg.cellId, 16);
    }
    if (tok.size() >= idx + 4 && !tok[idx + 3].empty()) {
        int rat = 0;
        auto [p, ec] = std::from_chars(tok[idx + 3].begin(), tok[idx + 3].end(), rat, 10);
        if (ec == std::errc() && p == tok[idx + 3].end()) {
            reg.networkType = rat;
        }
    }
    return AtResponse::make(std::move(reg));
}
}  // namespace

AtResponse::ParseResult AtResponse::parse(const std::string_view str) {
#define CMD(C) AtResponse::C::id(), &AtResponse::C::parse
    static const ValueParser plusValueParsers[] = {
        { CMD(CPIN),        false },
        { CMD(CPINR),       false },
        { CMD(CRSM),        false },
        { CMD(CFUN),        false },
        { CMD(CREG),        false },
        { CMD(CEREG),       false },
        { CMD(CGREG),       false },
        { CMD(CTEC),        false },
        { CMD(COPS),        true },
        { CMD(WRMP),        false },
        { CMD(CCSS),        false },
        { CMD(CSQ),         false },
        { CMD(CLCC),        true },
        { CMD(CCFCU),       true },
        { CMD(CCWA),        false },
        { CMD(CUSATD),      false },
        { CMD(CUSATP),      false },
        { CMD(CUSATE),      false },
        { CMD(CUSATT),      false },
        { CMD(CUSATEND),    false },
        { CMD(CGDCONT),     true },
        { CMD(CGCONTRDP),   false },
        { CMD(CGPADDR),     false },
        { CMD(EIF),         false },
        { CMD(CLCK),        false },
        { CMD(CSIM),        false },
        { CMD(CGLA),        false },
        { CMD(CCHC),        false },
        { CMD(CLIP),        false },
        { CMD(CLIR),        false },
        { CMD(CMUT),        false },
        { CMD(WSOS),        false },
        { CMD(CSCA),        false },
        { CMD(CSCB),        false },
        { CMD(CMGS),        false },
        { CMD(CMGW),        false },
        { CMD(CmeError),    false },
        { CMD(CmsError),    false },
    };

    static const ValueParser percentValueParsers[] = {
        { CMD(CTZV),     false },
        { CMD(CGFPCCFG), false },
    };

    static const ValueParser caretValueParsers[] = {
        { CMD(MBAU),     false },
    };
#undef CMD

    static constexpr std::string_view kRING = "RING\r"sv;
    if (str.starts_with(kRING)) {
        return { int(kRING.size()), AtResponse::make(RING()) };
    }

    static constexpr std::string_view kCMT = "+CMT:"sv;
    if (str.starts_with(kCMT)) {
        const std::string_view trimmed = ltrim(str.substr(kCMT.size()));
        const auto [consumed, response] = AtResponse::CMT::parse(trimmed);
        if (consumed > 0) {
            return { int(consumed + str.size() - trimmed.size()), std::move(response) };
        } else {
            return { consumed, nullptr };
        }
    }

    static constexpr std::string_view kCDS = "+CDS:"sv;
    if (str.starts_with(kCDS)) {
        const std::string_view trimmed = ltrim(str.substr(kCDS.size()));
        const auto [consumed, response] = AtResponse::CDS::parse(trimmed);
        if (consumed > 0) {
            return { int(consumed + str.size() - trimmed.size()), std::move(response) };
        } else {
            return { consumed, nullptr };
        }
    }

    switch (str.front()) {
    case '+': return parseCmds(str,
                               std::begin(plusValueParsers),
                               std::end(plusValueParsers));

    case '%': return parseCmds(str,
                               std::begin(percentValueParsers),
                               std::end(percentValueParsers));
    case '^': return parseCmds(str,
                               std::begin(caretValueParsers),
                               std::end(caretValueParsers));
    }

    static constexpr std::string_view kSmsPromptCr = "> \r"sv;
    static constexpr std::string_view kSmsPrompt = "> "sv;
    if (str.starts_with(kSmsPromptCr)) {
        return { int(kSmsPromptCr.size()), AtResponse::make(SmsPrompt()) };
    } else if (str == kSmsPrompt) {
        return { int(kSmsPrompt.size()), AtResponse::make(SmsPrompt()) };
    }

    static constexpr std::string_view kOKr = "OK\r"sv;
    if (str.starts_with(kOKr)) {
        return { int(kOKr.size()), AtResponse::make(OK()) };
    }

    static constexpr std::string_view kERRORr = "ERROR\r"sv;
    if (str.starts_with(kERRORr)) {
        return { int(kERRORr.size()), AtResponse::make(ERROR()) };
    }

    // Consume modem command echoes (e.g. "ATE0Q0V1\r") before ATE0 takes effect.
    if (str.size() >= 2 &&
        (str[0] == 'A' || str[0] == 'a') &&
        (str[1] == 'T' || str[1] == 't')) {
        const size_t cr = str.find(kCR);
        if (cr == str.npos) {
            return { 0, nullptr };
        }
        return { int(cr + 1), nullptr };
    }

    const size_t pos = str.find(krOKr);
    if (pos != str.npos) {
        std::string value(str.begin(), str.begin() + pos);
        return { int(pos + krOKr.size()), make(std::move(value)) };
    }

    return { 0, nullptr };
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CmeError"
AtResponsePtr AtResponse::CmeError::parse(const std::string_view str) {
    RadioError err;

    if (str.compare(atCmds::kCmeErrorOperationNotAllowed) == 0) {
        err = RadioError::OPERATION_NOT_ALLOWED;
    } else if (str.compare(atCmds::kCmeErrorOperationNotSupported) == 0) {
        err = RadioError::REQUEST_NOT_SUPPORTED;
    } else if (str.compare(atCmds::kCmeErrorSimNotInserted) == 0) {
        err = RadioError::SIM_ABSENT;
    } else if (str.compare(atCmds::kCmeErrorSimPinRequired) == 0) {
        err = RadioError::SIM_PIN2;
    } else if (str.compare(atCmds::kCmeErrorSimPukRequired) == 0) {
        err = RadioError::SIM_PUK2;
    } else if (str.compare(atCmds::kCmeErrorSimBusy) == 0) {
        err = RadioError::SIM_BUSY;
    } else if (str.compare(atCmds::kCmeErrorIncorrectPassword) == 0) {
        err = RadioError::PASSWORD_INCORRECT;
    } else if (str.compare(atCmds::kCmeErrorMemoryFull) == 0) {
        err = RadioError::SIM_FULL;
    } else if (str.compare(atCmds::kCmeErrorInvalidIndex) == 0) {
        err = RadioError::INVALID_ARGUMENTS;
    } else if (str.compare(atCmds::kCmeErrorNotFound) == 0) {
        err = RadioError::NO_SUCH_ELEMENT;
    } else if (str.compare(atCmds::kCmeErrorInvalidCharactersInTextString) == 0) {
        err = RadioError::GENERIC_FAILURE;
    } else if (str.compare(atCmds::kCmeErrorNoNetworkService) == 0) {
        err = RadioError::NO_NETWORK_FOUND;
    } else if (str.compare(atCmds::kCmeErrorNetworkNotAllowedEmergencyCallsOnly) == 0) {
        err = RadioError::NETWORK_REJECT;
    } else if (str.compare(atCmds::kCmeErrorInCorrectParameters) == 0) {
        err = RadioError::INVALID_ARGUMENTS;
    } else if (str.compare(atCmds::kCmeErrorNetworkNotAttachedDueToMTFunctionalRestrictions) == 0) {
        err = RadioError::NETWORK_REJECT;
    } else if (str.compare(atCmds::kCmeErrorFixedDialNumberOnlyAllowed) == 0) {
        err = RadioError::GENERIC_FAILURE;
    } else {
        err = RadioError::GENERIC_FAILURE;
    }
    RLOGW("CmeError: code='%*.*s' -> %s",
          int(str.size()), int(str.size()), str.data(), toString(err).c_str());

    CmeError cmeErr = {
        .error = err,
    };

    return make(std::move(cmeErr));
}

RadioError AtResponse::CmeError::getErrorAndLog(
        const char* klass, const char* func, int line) const {
    RLOGE("%s:%s:%d failure: %s", klass, func, line,
          toString(error).c_str());
    return error;
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CmsError"
AtResponsePtr AtResponse::CmsError::parse(const std::string_view str) {
    CmsError cmsErr = {
        .message = toString(str),
    };

    return make(std::move(cmsErr));
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CPIN"
AtResponsePtr AtResponse::CPIN::parse(const std::string_view str) {
    CPIN cpin;
    if (str == "READY"sv) {
        cpin.state = CPIN::State::READY;
    } else if (str == "NOT READY"sv) {
        cpin.state = CPIN::State::NOT_READY;
    } else if (str == "SIM PIN"sv || str == "SIM PIN2"sv) {
        cpin.state = CPIN::State::PIN;
    } else if (str == "SIM PUK"sv || str == "SIM PUK2"sv) {
        cpin.state = CPIN::State::PUK;
    } else {
        RLOGW("Unhandled +CPIN state: '%*.*s', treating as NOT_READY",
              int(str.size()), int(str.size()), str.data());
        cpin.state = CPIN::State::NOT_READY;
    }

    return make(std::move(cpin));
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CPINR"
AtResponsePtr AtResponse::CPINR::parse(const std::string_view str) {
    CPINR cpinr;

    Parser parser(str);
    std::string_view unused;
    if (!parser(&unused, ',')
               (&cpinr.remainingRetryTimes).skip(',')
               (&cpinr.maxRetryTimes).fullMatch()) {
        return FAILURE_V(makeParseErrorFor<CPINR>(),
                         "Can't parse: '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }

    return make(std::move(cpinr));
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CRSM"
AtResponsePtr AtResponse::CRSM::parse(const std::string_view str) {
    CRSM crsm;

    std::string_view p = ltrim(str);
    auto readInt = [&p](int& out) -> bool {
        p = ltrim(p);
        auto [ptr, ec] = std::from_chars(p.data(), p.data() + p.size(), out, 10);
        if (ec != std::errc{}) return false;
        p = std::string_view(ptr, static_cast<size_t>((p.data() + p.size()) - ptr));
        return true;
    };

    if (!readInt(crsm.sw1)) goto err;
    p = ltrim(p);
    if (!p.starts_with(',')) goto err;
    p = p.substr(1);
    if (!readInt(crsm.sw2)) goto err;
    p = ltrim(p);
    if (!p.empty()) {
        if (!p.starts_with(',')) goto err;
        crsm.response = toString(trimQuotes(p.substr(1)));
    }

    return make(std::move(crsm));

err:
    return FAILURE_V(makeParseErrorFor<CRSM>(),
                     "Can't parse: '%*.*s'",
                     int(str.size()), int(str.size()), str.data());
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CFUN"
AtResponsePtr AtResponse::CFUN::parse(const std::string_view str) {
    using modem::RadioState;

    int state;
    Parser parser(str);
    if (parser(&state).fullMatch()) {
        CFUN cfun = {
            .state = state ? RadioState::ON : RadioState::OFF,
        };
        return make(std::move(cfun));
    } else {
        return FAILURE_V(makeParseErrorFor<CFUN>(),
                         "Can't parse: '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CREG"
AtResponsePtr AtResponse::CREG::parse(const std::string_view str) {
    return parseRegTokens<CREG>(str);
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CGREG"
AtResponsePtr AtResponse::CGREG::parse(const std::string_view str) {
    return parseRegTokens<CGREG>(str);
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CEREG"
AtResponsePtr AtResponse::CEREG::parse(const std::string_view str) {
    return parseRegTokens<CEREG>(str);
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CTEC"
/*      +CTEC: current (decimal),preferred_bitmask (hex)
 *  OR
 *      +CTEC: comma_separated_list_of_supported (decimal)
 *  OR
 *      +CTEC: current (decimal)
 *  OR
 *      +CTEC: DONE
*/
AtResponsePtr AtResponse::CTEC::parse(const std::string_view str) {
    CTEC ctec;

    size_t i = 0;
    while (true) {
        const size_t comma = str.find(',', i);
        if (comma != std::string_view::npos) {
            ctec.values.push_back(std::string(str.substr(i, comma - i)));
            i = comma + 1;
        } else {
            ctec.values.push_back(std::string(str.substr(i)));
            break;
        }
    }

    return make(std::move(ctec));
}

std::optional<ratUtils::ModemTechnology> AtResponse::CTEC::getCurrentModemTechnology() const {
    using ratUtils::ModemTechnology;

    if ((values.size() == 0) || (values.size() > 2) ||
            ((values.size() == 1) && (values[0] == "DONE"))) {
        return std::nullopt;
    }

    int mtech;
    std::from_chars_result r =
        std::from_chars(&*values[0].begin(), &*values[0].end(), mtech, 10);

    if ((r.ec != std::errc()) || (r.ptr != &*values[0].end())) {
        return FAILURE(std::nullopt);
    }

    for (unsigned i = static_cast<unsigned>(ModemTechnology::GSM);
                  i <= static_cast<unsigned>(ModemTechnology::NR); ++i) {
        if (mtech & (1U << i)) {
            return static_cast<ratUtils::ModemTechnology>(i);
        }
    }

    return FAILURE(std::nullopt);
}

bool AtResponse::CTEC::isDONE() const {
    return (values.size() == 1) && (values[0] == "DONE");
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "COPS"
/*      "+COPS: 0,0,longName\r+COPS: 0,1,shortName\r+COPS: 0,2,numeric\r"
 *  OR
 *      "+COPS: (state,longName,shortName,numeric),(...),...\r"
 *  OR
 *      "+COPS: selectionMode,2,numeric\r"
 *  OR
 *      "+COPS: selectionMode,0,0\r"
 *  OR
 *      "+COPS: 0,0,0\r"
 */
AtResponsePtr AtResponse::COPS::parse(const std::string_view str) {
    COPS cops;

    Parser parser(str);
    if (!parser.skip("+COPS:").skip(' ').hasMore()) { goto err; }

    if (parser.front() == '(') {
        while (parser.matchSoFar()) {
            COPS::OperatorInfo operatorInfo;
            int state;
            std::string_view numericAndAct;

            if (parser.skip('(')(&state).skip(',')
                                (&operatorInfo.longName, ',')
                                (&operatorInfo.shortName, ',')
                                (&numericAndAct, ')').matchSoFar()) {
                const size_t comma = numericAndAct.find(',');
                const std::string_view numeric = (comma == std::string_view::npos)
                    ? numericAndAct : numericAndAct.substr(0, comma);
                const std::string_view act = (comma == std::string_view::npos)
                    ? std::string_view{} : numericAndAct.substr(comma + 1);
                // Trailing 3GPP mode/format tuples like (0,1,2,3,4) lack quoted operator strings.
                const bool looksLikeOperator =
                    (operatorInfo.longName.empty() || operatorInfo.longName.front() == '"') &&
                    (operatorInfo.shortName.empty() || operatorInfo.shortName.front() == '"') &&
                    (numeric.empty() || numeric.front() == '"');
                if (!looksLikeOperator && !cops.operators.empty()) {
                    break;
                }
                operatorInfo.state = static_cast<COPS::OperatorInfo::State>(state);
                operatorInfo.longName = toString(trimQuotes(operatorInfo.longName));
                operatorInfo.shortName = toString(trimQuotes(operatorInfo.shortName));
                operatorInfo.numeric = toString(trimQuotes(numeric));
                operatorInfo.act = toString(trimQuotes(act));
                cops.operators.push_back(std::move(operatorInfo));

                if (parser.front() == ',') {
                    parser.skip(',');
                    // 3GPP AT+COPS=? appends ,,(modes),(formats) after the last operator.
                    if (parser.front() != '(') {
                        break;
                    }
                } else {
                    break;
                }
            } else if (!cops.operators.empty()) {
                break;
            } else {
                goto err;
            }
        }

        return make(std::move(cops));
    }

    {
        COPS::OperatorInfo currentOp;
        currentOp.state = COPS::OperatorInfo::State::CURRENT;
        bool hasOp = false;
        size_t pos = 0;

        while (pos < str.size()) {
            size_t eol = str.find_first_of("\r\n", pos);
            std::string_view line = (eol == str.npos) ? str.substr(pos) : str.substr(pos, eol - pos);
            pos = (eol == str.npos) ? str.size() : eol + 1;
            line = ltrim(line);
            if (!line.starts_with("+COPS:")) continue;
            line = ltrim(line.substr(6));

            std::vector<std::string_view> f;
            size_t lp = 0;
            while (lp <= line.size()) {
                size_t comma = line.find(',', lp);
                if (comma == line.npos) {
                    f.push_back(trimQuotes(line.substr(lp)));
                    break;
                }
                f.push_back(trimQuotes(line.substr(lp, comma - lp)));
                lp = comma + 1;
            }
            if (f.empty()) continue;

            int mode = 0;
            if (std::from_chars(f[0].begin(), f[0].end(), mode, 10).ec == std::errc()) {
                cops.networkSelectionMode = static_cast<COPS::NetworkSelectionMode>(mode);
            }
            if (f.size() < 3) continue;

            int fmt = -1;
            if (std::from_chars(f[1].begin(), f[1].end(), fmt, 10).ec != std::errc()) continue;
            if (f[2] == "0"sv || f[2].empty()) continue;

            hasOp = true;
            if (fmt == 0) currentOp.longName = toString(f[2]);
            else if (fmt == 1) currentOp.shortName = toString(f[2]);
            else if (fmt == 2) {
                currentOp.numeric = toString(f[2]);
                cops.numeric = currentOp.numeric;
            }
        }

        if (hasOp) {
            cops.operators.push_back(std::move(currentOp));
        }
        return make(std::move(cops));
    }

err:
    return FAILURE_V(makeParseErrorFor<COPS>(),
                     "Can't parse: '%*.*s'",
                     int(str.size()), int(str.size()), str.data());
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "WRMP"
AtResponsePtr AtResponse::WRMP::parse(const std::string_view str) {
    int cdmaRoamingPreference;

    Parser parser(str);
    if (!parser(&cdmaRoamingPreference).fullMatch()) {
        return FAILURE_V(makeParseErrorFor<WRMP>(),
                         "Can't parse: '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }

    WRMP wrmp = {
        .cdmaRoamingPreference =
            static_cast<network::CdmaRoamingType>(cdmaRoamingPreference),
    };

    return make(std::move(wrmp));
}


#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CCSS"
AtResponsePtr AtResponse::CCSS::parse(const std::string_view str) {
    CCSS ccss;
    int source;

    Parser parser(str);
    if (parser(&source).fullMatch()) {
        ccss.source = static_cast<sim::CdmaSubscriptionSource>(source);
        return make(std::move(ccss));
    } else {
        return FAILURE_V(makeParseErrorFor<CCSS>(),
                         "Can't parse: '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CSQ"
AtResponsePtr AtResponse::CSQ::parse(const std::string_view str) {
    constexpr size_t kMaxSize = 22;
    int values[kMaxSize];

    Parser parser(str);
    if (!parser.skip(' ')(&values[0]).skip(' ').matchSoFar()) {
        return FAILURE_V(makeParseErrorFor<CSQ>(),
                         "Can't parse: '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }

    size_t n;
    for (n = 1; parser.hasMore() && (n < kMaxSize); ++n) {
        if (!parser.skip(',').skip(' ')(&values[n]).skip(' ').matchSoFar()) {
            return FAILURE_V(makeParseErrorFor<CSQ>(),
                             "Can't parse: '%*.*s'",
                             int(str.size()), int(str.size()), str.data());
        }
    }

    if (!parser.fullMatch()) {
        return FAILURE_V(makeParseErrorFor<CSQ>(),
                         "Can't parse: '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }

    CSQ csq;
    switch (n) {
    case 22:
        csq.wcdma_signalStrength = values[14];
        if (csq.wcdma_signalStrength != kUnknown) {
            csq.wcdma_rscp = 42;
            csq.wcdma_ecno = 19;
        }
        csq.wcdma_bitErrorRate = values[15];
        csq.nr_ssRsrp = values[16];
        csq.nr_ssRsrq = values[17];
        csq.nr_ssSinr = values[18];
        csq.nr_csiRsrp = values[19];
        csq.nr_csiRsrq = values[20];
        csq.nr_csiSinr = values[21];
        [[fallthrough]];

    case 14:
        csq.tdscdma_rscp = values[13];
        [[fallthrough]];

    case 13:
        csq.lte_timingAdvance = values[12];
        [[fallthrough]];

    case 12:
        csq.gsm_signalStrength = values[0];
        csq.gsm_bitErrorRate = values[1];
        csq.cdma_dbm = values[2];
        csq.cdma_ecio = values[3];
        csq.evdo_dbm = values[4];
        csq.evdo_ecio = values[5];
        csq.evdo_signalNoiseRatio = values[6];
        csq.lte_signalStrength = values[7];
        csq.lte_rsrp = values[8];
        csq.lte_rsrq = values[9];
        csq.lte_rssnr = values[10];
        csq.lte_cqi = values[11];
        break;

    case 2:
        if (values[0] >= 0 && values[0] <= 31) {
            const int32_t rssi = values[0];
            // Positive -dBm magnitude (44..140) expected by Android Lte/Wcdma SignalStrength.
            const int32_t dbmMag = 113 - 2 * rssi;
            csq.gsm_signalStrength = rssi;
            csq.wcdma_signalStrength = rssi;
            csq.wcdma_rscp = dbmMag;
            csq.lte_signalStrength = rssi;
            csq.lte_rsrp = dbmMag;
        }
        csq.gsm_bitErrorRate = values[1];
        break;

    default:
        return FAILURE_V(makeParseErrorFor<CSQ>(),
                         "Unexpected size: %zu", n);
    }

    return make(std::move(csq));
}

network::SignalStrength AtResponse::CSQ::toSignalStrength() const {
    return {
        .gsm = {
            .signalStrength = gsm_signalStrength,
            .bitErrorRate = gsm_bitErrorRate,
            .timingAdvance = gsm_timingAdvance,
        },
        .cdma = {
            .dbm = cdma_dbm,
            .ecio = cdma_ecio,
        },
        .evdo = {
            .dbm = evdo_dbm,
            .ecio = evdo_ecio,
            .signalNoiseRatio = evdo_signalNoiseRatio,
        },
        .lte = {
            .signalStrength = lte_signalStrength,
            .rsrp = lte_rsrp,
            .rsrq = lte_rsrq,
            .rssnr = lte_rssnr,
            .cqi = lte_cqi,
            .timingAdvance = lte_timingAdvance,
            .cqiTableIndex = lte_cqiTableIndex,
        },
        .tdscdma = {
            .signalStrength = tdscdma_signalStrength,
            .bitErrorRate = tdscdma_bitErrorRate,
            .rscp = tdscdma_rscp,
        },
        .wcdma = {
            .signalStrength = wcdma_signalStrength,
            .bitErrorRate = wcdma_bitErrorRate,
            .rscp = wcdma_rscp,
            .ecno = wcdma_ecno,
        },
        .nr = {
            .ssRsrp = nr_ssRsrp,
            .ssRsrq = nr_ssRsrq,
            .ssSinr = nr_ssSinr,
            .csiRsrp = nr_csiRsrp,
            .csiRsrq = nr_csiRsrq,
            .csiSinr = nr_csiSinr,
            .csiCqiTableIndex = nr_csiCqiTableIndex,
            .timingAdvance = nr_timingAdvance,
        },
    };
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CLCC"
AtResponsePtr AtResponse::CLCC::parse(const std::string_view str) {
    CLCC clcc;

    Parser parser(str);
    while (parser.hasMore()) {
        int index;
        int dir;
        int state;
        int mode;
        int mpty;
        int type;
        std::string number;

        // +CLCC: <index>,<dir>,<state>,<mode>,<mpty>,<number>,<type>\r
        if (parser.skip("+CLCC:").skip(' ')(&index).skip(',')
                  (&dir).skip(',')(&state).skip(',')
                  (&mode).skip(',')(&mpty).skip(',')
                  (&number, ',')(&type).skip(kCR).matchSoFar()) {

            voice::Call call = {
                .state = state,
                .index = index,
                .toa = type,
                .isMpty = (mpty != 0),
                .isMT = (dir != 0),
                .isVoice = (mode == 0),
                .number = std::move(number),
            };

            clcc.calls.push_back(std::move(call));
            while (parser.front() == kCR) {
                parser.skip(kCR);
            }
        } else {
            return FAILURE_V(makeParseErrorFor<CLCC>(),
                             "Can't parse '%*.*s'",
                             int(str.size()), int(str.size()), str.data());
        }
    }

    return make(std::move(clcc));
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CCFCU"
AtResponsePtr AtResponse::CCFCU::parse(const std::string_view str) {
    CCFCU ccfcu;

    Parser parser(str);
    while (parser.hasMore()) {
        voice::CallForwardInfo cfi;
        int numberType;
        std::string_view ignore;
        if (parser.skip("+CCFCU:").skip(' ')(&cfi.status).skip(',')
                (&cfi.serviceClass).skip(',')(&numberType).skip(',')
                (&cfi.toa).skip(',').skip('"')(&cfi.number, '"').matchSoFar()) {
            switch (parser.front()) {
            case ',':
                if (!parser.skip(',')(&ignore, ',')(&ignore, ',')
                          (&cfi.timeSeconds).skip(kCR).matchSoFar()) {
                    return FAILURE_V(makeParseErrorFor<CCFCU>(),
                                     "Can't parse '%*.*s'",
                                     int(str.size()), int(str.size()), str.data());
                }
                break;

            case kCR:
                parser.skip(kCR);
                break;

            default:
                return FAILURE_V(makeParseErrorFor<CCFCU>(),
                                 "Can't parse '%*.*s'",
                                 int(str.size()), int(str.size()), str.data());
            }

            ccfcu.callForwardInfos.push_back(std::move(cfi));
        } else {
            return FAILURE_V(makeParseErrorFor<CCFCU>(),
                             "Can't parse '%*.*s'",
                             int(str.size()), int(str.size()), str.data());
        }
    }

    return make(std::move(ccfcu));
}


#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CCWA"
AtResponsePtr AtResponse::CCWA::parse(const std::string_view str) {
    CCWA ccwa;
    int mode;

    Parser parser(str);
    if (parser(&mode).skip(',')(&ccwa.serviceClass).fullMatch()) {
        ccwa.enable = (mode == 1);
        return make(std::move(ccwa));
    } else {
        return FAILURE_V(makeParseErrorFor<CCWA>(),
                         "Can't parse '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CUSATD"
AtResponsePtr AtResponse::CUSATD::parse(const std::string_view str) {
    CUSATD cusatd;

    Parser parser(str);
    if (parser(&cusatd.a).skip(',').skip(' ')(&cusatd.a).fullMatch()) {
        return make(std::move(cusatd));
    } else {
        return FAILURE_V(makeParseErrorFor<CUSATD>(),
                         "Can't parse '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CUSATP"
AtResponsePtr AtResponse::CUSATP::parse(const std::string_view str) {
    CUSATP cusatp = {
        .cmd = toString(str),
    };

    return make(std::move(cusatp));
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CUSATE"
AtResponsePtr AtResponse::CUSATE::parse(const std::string_view str) {
    CUSATE cusate = {
        .response = toString(str),
    };

    return make(std::move(cusate));
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CUSATT"
AtResponsePtr AtResponse::CUSATT::parse(const std::string_view str) {
    CUSATT cusatt;

    Parser parser(str);
    if (parser(&cusatt.value).fullMatch()) {
        return make(std::move(cusatt));
    } else {
        return FAILURE_V(makeParseErrorFor<CUSATT>(),
                         "Can't parse '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CUSATEND"
AtResponsePtr AtResponse::CUSATEND::parse(const std::string_view) {
    return make(CUSATEND());
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CLCK"
AtResponsePtr AtResponse::CLCK::parse(const std::string_view str) {
    CLCK clck;

    switch (str.front()) {
    case '0': clck.locked = false; break;
    case '1': clck.locked = true; break;
    default:
        return FAILURE_V(makeParseErrorFor<CLCK>(),
                         "Can't parse '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }

    return make(std::move(clck));
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CSIM"
AtResponsePtr AtResponse::CSIM::parse(const std::string_view str) {
    Parser parser(str);
    int len;

    if (parser(&len).skip(',').matchSoFar()) {
        const std::string_view response = parser.remaining();

        if (len == response.size()) {
            CSIM csim = {
                .response = toString(response),
            };

            return make(std::move(csim));
        }
    }

    return FAILURE_V(makeParseErrorFor<CSIM>(),
                     "Can't parse '%*.*s'",
                     int(str.size()), int(str.size()), str.data());
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CGLA"
AtResponsePtr AtResponse::CGLA::parse(const std::string_view str) {
    Parser parser(str);
    int len;

    if (parser(&len).skip(',').matchSoFar()) {
        const std::string_view response = parser.remaining();

        if (len == response.size()) {
            CGLA cgla = {
                .response = toString(response),
            };

            return make(std::move(cgla));
        }
    }

    return FAILURE_V(makeParseErrorFor<CGLA>(),
                     "Can't parse '%*.*s'",
                     int(str.size()), int(str.size()), str.data());
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CCHC"
AtResponsePtr AtResponse::CCHC::parse(const std::string_view) {
    return make(CCHC());
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CLIP"
AtResponsePtr AtResponse::CLIP::parse(const std::string_view str) {
    int enable;
    int status;

    Parser parser(str);
    if (parser(&enable).skip(',')(&status).fullMatch()) {
        CLIP clip;
        clip.enable = enable != 0;
        clip.status = static_cast<voice::ClipStatus>(status);

        return make(std::move(clip));
    } else {
        return FAILURE_V(makeParseErrorFor<CLIP>(),
                         "Can't parse '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CLIR"
AtResponsePtr AtResponse::CLIR::parse(const std::string_view str) {
    CLIR clir;
    Parser parser(str);
    if (parser(&clir.n).skip(',')(&clir.m).fullMatch()) {
        return make(std::move(clir));
    } else {
        return FAILURE_V(makeParseErrorFor<CLIR>(),
                         "Can't parse '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CMUT"
AtResponsePtr AtResponse::CMUT::parse(const std::string_view str) {
    int on;
    Parser parser(str);
    if (parser(&on).fullMatch()) {
        CMUT cmut;
        cmut.on = (on != 0);
        return make(std::move(cmut));
    } else {
        return FAILURE_V(makeParseErrorFor<CMUT>(),
                         "Can't parse '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "WSOS"
AtResponsePtr AtResponse::WSOS::parse(const std::string_view str) {
    int isEmergencyMode;
    Parser parser(str);
    if (parser(&isEmergencyMode).fullMatch()) {
        WSOS wsos;
        wsos.isEmergencyMode = (isEmergencyMode != 0);
        return make(std::move(wsos));
    } else {
        return FAILURE_V(makeParseErrorFor<WSOS>(),
                         "Can't parse '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CSCA"
AtResponsePtr AtResponse::CSCA::parse(const std::string_view str) {
    CSCA csca;

    Parser parser(str);
    if (!parser(&csca.sca, ',')(&csca.tosca).fullMatch()) {
        return FAILURE_V(makeParseErrorFor<CSCA>(),
                         "Can't parse '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }

    return make(std::move(csca));
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CSCB"
AtResponsePtr AtResponse::CSCB::parse(const std::string_view str) {
    CSCB cscb;
    std::string_view serviceId;
    std::string_view codeScheme;

    Parser parser(str);
    if (!parser(&cscb.mode).skip(',')
               .skip('"')(&serviceId, '"').skip(',')
               .skip('"')(&codeScheme, '"').fullMatch()) {
fail:   return FAILURE_V(makeParseErrorFor<CSCB>(),
                         "Can't parse '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }

    auto maybeIds = parseIds(serviceId);
    if (!maybeIds) {
        goto fail;
    }
    cscb.serviceId = std::move(maybeIds.value());

    maybeIds = parseIds(codeScheme);
    if (!maybeIds) {
        goto fail;
    }
    cscb.codeScheme = std::move(maybeIds.value());

    return make(std::move(cscb));
}

std::optional<std::vector<AtResponse::CSCB::Association>>
AtResponse::CSCB::parseIds(const std::string_view str) {
    std::vector<Association> ids;
    Parser parser(str);
    while (parser.hasMore()) {
        Association a;
        if (!parser(&a.from).matchSoFar()) {
            return std::nullopt;
        }

        if (parser.fullMatch()) {
            a.to = a.from;
            ids.push_back(a);
            break;
        }

        switch (parser.front()) {
        case '-':
            if (!parser.skip('-')(&a.to).matchSoFar()) {
                return std::nullopt;
            }
            ids.push_back(a);
            if (parser.fullMatch()) {
                break;
            } else if (parser.front() == ',') {
                parser.skip(',');
            } else {
                return std::nullopt;
            }
            break;

        case ',':
            parser.skip(',');
            break;

        default:
            return std::nullopt;
        }
    }

    return ids;
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CMGS"
AtResponsePtr AtResponse::CMGS::parse(const std::string_view str) {
    CMGS cmgs;

    Parser parser(str);
    if (!parser(&cmgs.messageRef).fullMatch()) {
        return FAILURE_V(makeParseErrorFor<CMGS>(),
                         "Can't parse '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }

    return make(std::move(cmgs));
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CMGW"
AtResponsePtr AtResponse::CMGW::parse(const std::string_view str) {
    CMGW cmgw;

    Parser parser(str);
    if (!parser(&cmgw.messageRef).fullMatch()) {
        return FAILURE_V(makeParseErrorFor<CMGS>(),
                         "Can't parse '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }

    return make(std::move(cmgw));
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CMT"
std::pair<int, AtResponsePtr> AtResponse::CMT::parse(const std::string_view str) {
    CMT cmt;
    std::string strPdu;

    Parser parser(str);
    if (parser.front() == '"') {
        std::string_view alpha;
        parser.skip('"')(&alpha, '"').skip(',');
    } else if (parser.front() == ',') {
        parser.skip(',');
    }
    if (parser(&cmt.something).skip(kCR).matchSoFar()) {
        if (parser(&strPdu, kCR).matchSoFar()) {
            if (hex2bin(strPdu, &cmt.pdu)) {
                return { parser.consumed(), make(std::move(cmt)) };
            }
        } else {
            return { 0, nullptr };
        }
    }

    auto err = std::make_pair(-1, makeParseErrorFor<CMT>());
    return FAILURE_V(err, "Can't parse '%*.*s'",
                     int(str.size()), int(str.size()), str.data());
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CDS"
std::pair<int, AtResponsePtr> AtResponse::CDS::parse(const std::string_view str) {
    CDS cds;
    std::string strPdu;

    Parser parser(str);
    if (parser(&cds.pduSize).skip(kCR).matchSoFar()) {
        if (parser(&strPdu, kCR).matchSoFar()) {
            if (hex2bin(strPdu, &cds.pdu)) {
                return { parser.consumed(), make(std::move(cds)) };
            }
        } else {
            return { 0, nullptr };
        }
    }

    auto err = std::make_pair(-1, makeParseErrorFor<CDS>());
    return FAILURE_V(err, "Can't parse '%*.*s'",
                     int(str.size()), int(str.size()), str.data());
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CGDCONT"
// +CGDCONT: <cid>,<pdp_type>,<APN>,<pdp_addr>,<d_comp>,<h_comp>\r
// 1,"IPV6","fast.t-mobile.com",,0,0
AtResponsePtr AtResponse::CGDCONT::parse(const std::string_view str) {
    CGDCONT cgdcont;

    Parser parser(str);
    while (parser.hasMore()) {
        CGDCONT::PdpContext pdpContext;

        if (parser.skip("+CGDCONT:").skip(' ')(&pdpContext.index).skip(',')
                  .skip('"')(&pdpContext.type, '"').skip(',')
                  .skip('"')(&pdpContext.apn, '"').skip(',')
                  (&pdpContext.addr, ',')(&pdpContext.dComp)
                  .skip(',')(&pdpContext.hComp).skip(' ').matchSoFar()) {
            cgdcont.contexts.push_back(std::move(pdpContext));
        } else {
            return FAILURE_V(makeParseErrorFor<CGDCONT>(),
                             "Can't parse '%*.*s'",
                             int(str.size()), int(str.size()), str.data());
        }
    }

    return make(std::move(cgdcont));
}

namespace {

/*
 * Parse a purely dot-separated list of byte octets (0..255).
 * Returns the octet count on success, or 0 if raw is not pure dotted octets
 * or exceeds maxOctets.
 */
size_t parseDottedOctets(const std::string_view raw, uint8_t* out, const size_t maxOctets) {
    if (raw.empty()) {
        return 0;
    }
    size_t count = 0;
    size_t pos = 0;
    while (pos <= raw.size()) {
        if (count >= maxOctets) {
            return 0;
        }
        const size_t dot = raw.find('.', pos);
        const std::string_view part = (dot == raw.npos)
            ? raw.substr(pos) : raw.substr(pos, dot - pos);
        if (part.empty()) {
            return 0;
        }
        unsigned val = 0;
        const auto [ptr, ec] = std::from_chars(part.data(), part.data() + part.size(), val, 10);
        if (ec != std::errc{} || ptr != part.data() + part.size() || val > 255) {
            return 0;
        }
        out[count++] = static_cast<uint8_t>(val);
        if (dot == raw.npos) {
            break;
        }
        pos = dot + 1;
    }
    return count;
}

/* Format 16 big-endian bytes as RFC 5952 compressed IPv6 text. */
std::string formatIpv6(const uint8_t* bytes) {
    uint16_t words[8]{};
    for (int i = 0; i < 8; ++i) {
        words[i] = static_cast<uint16_t>((static_cast<uint16_t>(bytes[2 * i]) << 8) |
                                         bytes[2 * i + 1]);
    }
    int bestStart = -1;
    int bestLen = 0;
    int curStart = -1;
    int curLen = 0;
    for (int i = 0; i < 8; ++i) {
        if (words[i] == 0) {
            if (curStart < 0) curStart = i;
            ++curLen;
            if (curLen > bestLen) {
                bestStart = curStart;
                bestLen = curLen;
            }
        } else {
            curStart = -1;
            curLen = 0;
        }
    }
    if (bestLen < 2) {
        bestStart = -1;
        bestLen = 0;
    }

    std::string out;
    out.reserve(39);
    for (int i = 0; i < 8; ++i) {
        if (i == bestStart) {
            out += "::";
            i += bestLen - 1;
            continue;
        }
        if (i > 0 && out.back() != ':') {
            out += ':';
        }
        char buf[5];
        const auto [endPtr, ec] = std::to_chars(buf, buf + sizeof(buf), words[i], 16);
        (void)ec;
        out.append(buf, static_cast<size_t>(endPtr - buf));
    }
    return out;
}

/* Count contiguous leading 1 bits in an N-byte network mask. */
int countMaskPrefixBits(const uint8_t* mask, const size_t len) {
    int bits = 0;
    for (size_t i = 0; i < len; ++i) {
        const uint8_t b = mask[i];
        if (b == 0xff) {
            bits += 8;
            continue;
        }
        for (int bit = 7; bit >= 0; --bit) {
            if ((b & (1U << bit)) != 0) {
                ++bits;
            } else {
                return bits;
            }
        }
        break;
    }
    return bits;
}

/* Normalize a single AT IP field (converting 16-octet dotted IPv6 to colon-hex). */
std::string normalizeAtIp(const std::string_view raw) {
    uint8_t octets[16]{};
    if (parseDottedOctets(raw, octets, 16) == 16) {
        return formatIpv6(octets);
    }
    return std::string(raw);
}

/* Normalize AT local_addr_and_subnet_mask into (address, prefixLen). */
void normalizeAtLocalAddr(const std::string_view raw, std::string& outAddr, int& outPrefix) {
    const size_t slash = raw.find('/');
    if (slash != raw.npos) {
        outAddr = normalizeAtIp(raw.substr(0, slash));
        const std::string_view pfx = raw.substr(slash + 1);
        std::from_chars(pfx.data(), pfx.data() + pfx.size(), outPrefix, 10);
        return;
    }

    uint8_t octets[32]{};
    const size_t n = parseDottedOctets(raw, octets, 32);
    if (n == 8) {
        // 3GPP TS 27.007 dotted IPv4 address.mask (4 address + 4 mask octets).
        int dots = 0;
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '.' && ++dots == 4) {
                outAddr = std::string(raw.substr(0, i));
                outPrefix = countMaskPrefixBits(octets + 4, 4);
                if (outPrefix == 0) outPrefix = 32;
                return;
            }
        }
    } else if (n == 16) {
        outAddr = formatIpv6(octets);
        outPrefix = 64;
        return;
    } else if (n == 32) {
        // 3GPP TS 27.007 dotted IPv6 address.mask (16 address + 16 mask octets).
        outAddr = formatIpv6(octets);
        outPrefix = countMaskPrefixBits(octets + 16, 16);
        if (outPrefix == 0) outPrefix = 64;
        return;
    }

    outAddr = std::string(raw);
    outPrefix = (outAddr.find(':') != std::string::npos) ? 64 : 32;
}

}  // namespace

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CGCONTRDP"
// +CGCONTRDP: <cid>,<bearer_id>,<apn>[,<local_addr_and_subnet_mask>[,<gw_addr>[,<DNS_prim>[,<DNS_sec>...]]]]
AtResponsePtr AtResponse::CGCONTRDP::parse(const std::string_view str) {
    std::vector<std::string_view> f;
    size_t pos = 0;
    while (pos <= str.size()) {
        size_t comma = str.find(',', pos);
        if (comma == str.npos) {
            f.push_back(trimQuotes(str.substr(pos)));
            break;
        }
        f.push_back(trimQuotes(str.substr(pos, comma - pos)));
        pos = comma + 1;
    }

    CGCONTRDP cgcontrdp;
    if (f.size() < 4 ||
        std::from_chars(f[0].begin(), f[0].end(), cgcontrdp.cid, 10).ec != std::errc{} ||
        std::from_chars(f[1].begin(), f[1].end(), cgcontrdp.bearer, 10).ec != std::errc{}) {
        return FAILURE_V(makeParseErrorFor<CGCONTRDP>(),
                         "Can't parse '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }
    cgcontrdp.apn = toString(f[2]);

    normalizeAtLocalAddr(f[3], cgcontrdp.localAddr, cgcontrdp.localAddrSize);

    if (f.size() >= 5) cgcontrdp.gwAddr = normalizeAtIp(f[4]);
    if (f.size() >= 6) cgcontrdp.dns1 = normalizeAtIp(f[5]);
    if (f.size() >= 7) cgcontrdp.dns2 = normalizeAtIp(f[6]);

    return make(std::move(cgcontrdp));
}


#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CGFPCCFG"
// 1,5000,32,0,1
AtResponsePtr AtResponse::CGFPCCFG::parse(const std::string_view str) {
    CGFPCCFG cgfpccfg;
    int status;
    int mtech;

    Parser parser(str);
    if (!parser(&status).skip(',')
               (&cgfpccfg.bandwidth).skip(',')
               (&mtech).skip(',')
               (&cgfpccfg.freq).skip(',')
               (&cgfpccfg.contextId).fullMatch()) {
        return FAILURE_V(makeParseErrorFor<CGFPCCFG>(),
                         "Can't parse '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }

    cgfpccfg.status = static_cast<network::CellConnectionStatus>(status);
    cgfpccfg.mtech = static_cast<ratUtils::ModemTechnology>(mtech);

    return make(std::move(cgfpccfg));
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "MBAU"
// <STATUS>,<KC>,<SRES>
// <STATUS>,<CK>,<IK>,<RES/AUTS>
AtResponsePtr AtResponse::MBAU::parse(const std::string_view str) {
    MBAU mbau;

    std::string_view kc;
    std::string_view sres;
    std::string_view ck;
    std::string_view ik;
    std::string_view resAuts;

    Parser parser(str);
    switch (std::count(str.begin(), str.end(), ',')) {
    default:
failed:
        return FAILURE_V(makeParseErrorFor<MBAU>(),
                         "Can't parse '%*.*s'",
                         int(str.size()), int(str.size()), str.data());

    case 0:
        if (!parser(&mbau.status).fullMatch()) {
            goto failed;
        }
        break;

    case 2:
        if (parser(&mbau.status).skip(',')(&kc, ',').matchSoFar()) {
            sres = parser.remaining();
        } else {
            goto failed;
        }
        break;

    case 3:
        if (parser(&mbau.status).skip(',')(&ck, ',')(&ik, ',').matchSoFar()) {
            resAuts = parser.remaining();
        } else {
            goto failed;
        }
        break;
    }

    if (!hex2bin(kc, &mbau.kc) || !hex2bin(sres, &mbau.sres) || !hex2bin(ck, &mbau.ck) ||
            !hex2bin(ik, &mbau.ik) || !hex2bin(resAuts, &mbau.resAuts)) {
        goto failed;
    }

    return make(std::move(mbau));
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CTZV"
// 24/11/05:17:01:32-32:0:America!Los_Angeles
AtResponsePtr AtResponse::CTZV::parse(const std::string_view str) {
    int yy, month, day, hh, mm, ss, tzOffset15m;
    char tzSign, daylight;

    Parser parser(str);
    parser.skip(' ')(&yy).skip('/')(&month).skip('/')(&day).skip(':')
          (&hh).skip(':')(&mm).skip(':')(&ss)
          (&tzSign)(&tzOffset15m).skip(':')(&daylight).skip(':');

    if (!parser.matchSoFar()) {
        return FAILURE_V(makeParseErrorFor<CTZV>(),
                         "Can't parse: '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }

    switch (tzSign) {
    case '+': break;
    case '-': tzOffset15m = -tzOffset15m; break;
    default:
        return FAILURE_V(makeParseErrorFor<CTZV>(),
                         "Unexpected timezone offset sign: '%*.*s'",
                         int(str.size()), int(str.size()), str.data());
    }

    CTZV ctzv = {
        .tzName = toString(parser.remaining()),
        .year = uint16_t(yy + 2000),
        .month = uint8_t(month),
        .day = uint8_t(day),
        .hour = uint8_t(hh),
        .isDaylightSaving = uint8_t(daylight != '0'),
        .minute = uint8_t(mm),
        .second = uint8_t(ss),
        .tzOffset15m = int8_t(tzOffset15m),
    };

    return make(std::move(ctzv));
}

std::string AtResponse::CTZV::nitzString() const {
    return std::format("{:02d}/{:02d}/{:02d}:{:02d}:{:02d}:{:02d}{:+d}:{:d}:{:s}",
                       year % 100, month, day, hour, minute, second,
                       tzOffset15m, isDaylightSaving, tzName.c_str());
}

std::string_view AtResponse::what() const {
    return visitR<std::string_view>(CmdIdVisitor());
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "EIF"
AtResponsePtr AtResponse::EIF::parse(const std::string_view str) {
    EIF eif;
    size_t comma = str.find(',');
    std::string_view idStr = trimQuotes(comma == str.npos ? str : str.substr(0, comma));
    int val = -1;
    if (std::from_chars(idStr.begin(), idStr.end(), val, 10).ec == std::errc()) {
        eif.ifId = val;
    }
    if (comma != str.npos) {
        std::string_view state = trimQuotes(str.substr(comma + 1));
        eif.up = (state.find("ifup") != state.npos || state == "1");
    }
    return make(std::move(eif));
}

#undef FAILURE_DEBUG_PREFIX
#define FAILURE_DEBUG_PREFIX "CGPADDR"
AtResponsePtr AtResponse::CGPADDR::parse(const std::string_view str) {
    CGPADDR addr;
    size_t pos = 0;
    size_t comma = str.find(',');
    std::string_view cidStr = trimQuotes(comma == str.npos ? str : str.substr(0, comma));
    std::from_chars(cidStr.begin(), cidStr.end(), addr.cid, 10);
    if (comma != str.npos) {
        pos = comma + 1;
        size_t comma2 = str.find(',', pos);
        addr.addr1 = normalizeAtIp(trimQuotes(comma2 == str.npos ? str.substr(pos)
                                                               : str.substr(pos, comma2 - pos)));
        if (comma2 != str.npos) {
            addr.addr2 = normalizeAtIp(trimQuotes(str.substr(comma2 + 1)));
        }
    }
    return make(std::move(addr));
}

void AtResponse::unexpected(const char* klass, const char* request,
                            const std::source_location location) const {
    const std::string_view r = what();
    const int rl = r.size();

    RLOGW("Unexpected response: '%*.*s' in %s:%s at %s:%d in %s", rl, rl, r.data(),
          klass, request, location.function_name(), location.line(),
          location.file_name());
}

std::string decodeIccidBcd(const std::string_view hex) {
    std::string out;
    out.reserve(hex.size());
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        const char lo = hex[i];
        const char hi = hex[i + 1];
        if (hi != 'F' && hi != 'f') out.push_back(hi);
        if (lo != 'F' && lo != 'f') out.push_back(lo);
    }
    return out;
}

bool isMtkSimStatusUrc(const std::string_view line) {
    return line.starts_with("+ESIMS:"sv) ||
           line.starts_with("+EUSIM:"sv) ||
           line.starts_with("+ECPIN:"sv) ||
           line == "+EIND: 1"sv ||
           line == "+EIND: 2"sv ||
           line == "+EIND: 128"sv;
}

}  // namespace implementation
}  // namespace radio
}  // namespace hardware
}  // namespace android
}  // namespace aidl
