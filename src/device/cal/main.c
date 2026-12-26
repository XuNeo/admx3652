#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "local.h"
#include "rate.h"
#include "self.h"

static const char* const gains[] = {
    [DVM_WIRE_GAIN_X1] = "x1",
    [DVM_WIRE_GAIN_X0P1] = "x0.1",
    [DVM_WIRE_GAIN_X10] = "x10",
};

static bool parse_uint(const char* text, uint32_t max, uint32_t* value)
{
    uint32_t number = 0;
    if (!*text)
        return false;
    for (const char* p = text; *p; p++) {
        if (*p < '0' || *p > '9')
            return false;
        uint32_t digit = *p - '0';
        if (number > max / 10 || (number == max / 10 && digit > max % 10))
            return false;
        number = number * 10 + digit;
    }
    *value = number;
    return true;
}

/* unit is 1000 (SPS to mHz) or 1000000 (V to uV). Extra zero decimals
 * preserve exact integer units; nonzero sub-unit digits are rejected.
 */
static bool parse_decimal(const char* text, uint32_t unit, uint32_t max,
    uint32_t* value)
{
    uint32_t whole = 0;
    uint32_t part = 0;
    uint32_t scale = unit / 10;
    uint32_t max_whole = max / unit;
    const char* p = text;
    while (*p >= '0' && *p <= '9') {
        uint32_t digit = *p++ - '0';
        if (whole > max_whole / 10 || (whole == max_whole / 10 && digit > max_whole % 10))
            return false;
        whole = whole * 10 + digit;
    }
    bool digits = p != text;
    if (*p == '.') {
        const char* first = ++p;
        while (*p >= '0' && *p <= '9') {
            if (scale != 0) {
                part += (*p - '0') * scale;
                scale /= 10;
            } else if (*p != '0') {
                return false;
            }
            p++;
        }
        digits |= p != first;
    }
    if (!digits || *p != '\0' || (whole == max_whole && part > max % unit))
        return false;
    *value = whole * unit + part;
    return true;
}

static const char* parse_self(int argc, char* argv[],
    struct dvm_cal_request* request)
{
    const char* operation = argv[3];
    bool list = !strcmp(operation, "list");
    if (list || !strcmp(operation, "clear")) {
        if (argc > 5)
            return "self list/clear accepts at most one actual RATE; no options";
        request->op = list ? DVM_CMD_GET_SELF_CAL : DVM_CMD_CLEAR_SELF_CAL;
        if (argc == 4)
            return NULL;
    } else {
        if (argc != 4)
            return "self expects RATE or rates; no extra arguments";
        if (!strcmp(operation, "rates")) {
            request->op = DVM_CMD_GET_SELF_RATES;
            return NULL;
        }
        request->op = DVM_CMD_SELF_CAL;
    }
    if (!parse_decimal(argv[argc - 1], 1000, DVM_SELF_MAX_RATE_MHZ, &request->rate_mhz)
        || request->rate_mhz <= DVM_SELF_LOW_RATE_MHZ)
        return "self rate must be >50 and <=12500 SPS in whole mHz";
    return NULL;
}

static const char* parse_external(int argc, char* argv[],
    struct dvm_cal_request* request)
{
    int first = 4;
    if (!strcmp(argv[3], "list"))
        request->op = DVM_CMD_GET_CALIBRATION;
    else if (!strcmp(argv[3], "clear")) {
        request->op = DVM_CMD_MANAGE_CAL;
        request->action = DVM_CAL_CLEAR;
    } else if (!strcmp(argv[3], "delete")) {
        uint32_t slot;
        if (argc < 5 || !parse_uint(argv[4], DVM_CAL_MAX_POINTS - 1, &slot))
            return "point ID must be an integer from 0 to 7";
        request->op = DVM_CMD_MANAGE_CAL;
        request->action = DVM_CAL_DELETE;
        request->value = slot;
        first = 5;
    } else {
        if (!parse_decimal(argv[3], 1000000, DVM_CAL_MAX_UV, &request->reference_uv))
            return "voltage must be 0 to 10 V in whole microvolts";
        request->op = DVM_CMD_CALIBRATE;
    }

    for (int i = first; i < argc; i++) {
        if (!strcmp(argv[i], "--gain")) {
            if (request->gain != DVM_CAL_GAIN_AUTO || i + 1 == argc)
                return "--gain requires one value and cannot be repeated";
            for (uint8_t g = 0; g < 3; g++)
                if (!strcmp(argv[i + 1], gains[g]))
                    request->gain = g;
            if (request->gain == DVM_CAL_GAIN_AUTO)
                return "--gain must be x1, x0.1 or x10";
            i++;
        } else if (!strcmp(argv[i], "--inl-only")) {
            if (request->action != DVM_CAL_CLEAR || request->value != 0)
                return "--inl-only is allowed once, only with ext clear";
            request->value = 1;
        } else {
            return "invalid option or extra argument";
        }
    }
    if (request->action == DVM_CAL_DELETE && request->gain == DVM_CAL_GAIN_AUTO)
        return "ext delete requires --gain";
    return NULL;
}

/* Parse the entire command before entering the service, even for reads. */
static const char* parse_request(int argc, char* argv[],
    struct dvm_cal_request* request)
{
    if (argc < 4)
        return "expected CHAN ext or self followed by an operation";
    const char* channel = argv[1];
    if (!strncmp(channel, "ch", 2))
        channel += 2;
    if ((channel[0] != '0' && channel[0] != '1') || channel[1] != '\0')
        return "channel must be 0, 1, ch0 or ch1";
    request->channel = channel[0] - '0';
    if (!strcmp(argv[2], "self"))
        return parse_self(argc, argv, request);
    if (!strcmp(argv[2], "ext"))
        return parse_external(argc, argv, request);
    return "expected ext or self; the implicit ext syntax is not supported";
}

static void usage(void)
{
    puts("usage: dvmcal CHAN ext VOLTS [--gain GAIN]\n"
         "       dvmcal CHAN ext list|clear [--gain GAIN]\n"
         "       dvmcal CHAN ext clear [--gain GAIN] --inl-only\n"
         "       dvmcal CHAN ext delete ID --gain GAIN\n"
         "       dvmcal CHAN self RATE|rates\n"
         "       dvmcal CHAN self list|clear [ACTUAL_RATE]\n"
         "       GAIN: x1, x0.1, x10; rates in SPS\n"
         "       list/clear: omit GAIN or ACTUAL_RATE for all on CHAN");
}

static int command_error(int ret, bool mutating)
{
    switch (ret) {
    case -ENODEV:
        puts("dvmcal: dvm_service is not running");
        return 1;
    case -EBUSY:
        puts("dvmcal: another calibration is pending or running");
        return 1;
    case -EINVAL:
    case -ENOENT:
        puts("dvmcal: invalid gain, operation, point ID or actual rate");
        return 1;
    case -ENOMEM:
        puts("dvmcal: not enough memory");
        break;
    case -ETIMEDOUT:
        puts("dvmcal: timed out waiting for dvm_service");
        break;
    default:
        printf("dvmcal: error %d\n", -ret);
        break;
    }
    if (mutating)
        puts("dvmcal: save status unknown; check with list");
    return 1;
}

static int list_external(const struct dvm_cal_request* request)
{
    uint8_t body[DVM_CAL_SNAPSHOT_SIZE];
    for (uint8_t g = 0; g < 3; g++) {
        if (request->gain != DVM_CAL_GAIN_AUTO && request->gain != g)
            continue;
        struct dvm_cal_request query = *request;
        query.gain = g;
        int ret = dvm_cal_local_command(&query, body);
        if (ret < 0)
            return command_error(ret, false);
        printf("CH%u %s: zero=%u valid=%u code=%" PRIu32
               " reference=%" PRIu32 " reference_uv=%" PRIu32 "\n",
            request->channel, gains[g], body[0] & 1, (body[0] >> 1) & 1,
            dvm_get_le24(body + 1), dvm_get_le24(body + 4), dvm_get_le32(body + 7));
        query.op = DVM_CMD_GET_CAL_POINT;
        for (uint8_t i = 0; i < DVM_CAL_MAX_POINTS; i++) {
            query.value = i;
            ret = dvm_cal_local_command(&query, body);
            if (ret < 0)
                return command_error(ret, false);
            uint32_t uv = dvm_get_le32(body + 3);
            if (uv != 0)
                printf("  point %u: code=%" PRIu32 " uv=%" PRIu32 "\n",
                    i, dvm_get_le24(body), uv);
        }
    }
    return 0;
}

static int list_self_table(struct dvm_cal_request* request)
{
    uint8_t body[DVM_CAL_SNAPSHOT_SIZE];
    request->value = UINT8_MAX;
    int ret = dvm_cal_local_command(request, body);
    if (ret < 0)
        return command_error(ret, false);
    printf("CH%u self: queried_rate_mhz=%" PRIu32 " rate_mhz=%" PRIu32
           " valid=%u points=%u\n",
        request->channel, request->rate_mhz,
        dvm_get_le32(body), body[8], body[9]);
    uint8_t count = body[9];
    for (uint8_t i = 0; i < count; i++) {
        request->value = i;
        ret = dvm_cal_local_command(request, body);
        if (ret < 0)
            return command_error(ret, false);
        printf("  point %u: high_q=%" PRIu32 " low_q=%" PRIu32 "\n",
            i, dvm_get_le32(body), dvm_get_le32(body + 4));
    }
    return 0;
}

static int list_self(struct dvm_cal_request* request)
{
    if (request->rate_mhz)
        return list_self_table(request);
    uint8_t count = dvm_rate_count();
    for (uint8_t i = 0; i < count; i++) {
        uint32_t canonical_mhz;
        int ret = dvm_rate_get(i, &canonical_mhz, &request->rate_mhz);
        if (ret < 0)
            return command_error(ret, false);
        ret = list_self_table(request);
        if (ret != 0)
            return ret;
    }
    return 0;
}

static int list_rates(uint8_t channel)
{
    uint8_t count = dvm_rate_count();
    printf("CH%u self rates: count=%u\n", channel, count);
    for (uint8_t i = 0; i < count; i++) {
        uint32_t request_mhz;
        uint32_t actual_mhz;
        int ret = dvm_rate_get(i, &request_mhz, &actual_mhz);
        if (ret < 0) {
            printf("dvmcal: self rates error %d\n", -ret);
            return 1;
        }
        printf("  rate %u: request_mhz=%" PRIu32 " actual_mhz=%" PRIu32 "\n",
            i, request_mhz, actual_mhz);
    }
    return 0;
}

static int run_calibration(const struct dvm_cal_request* request)
{
    static const char* const reasons[] = {
        "saved",
        "invalid reference",
        "calibrate zero first",
        "invalid ADC samples",
        "unstable input",
        "input differs from reference",
        "storage error",
        "invalid calibration coefficients",
        "board input limits unavailable",
    };
    bool self = request->op == DVM_CMD_SELF_CAL;
    uint32_t target = self ? request->rate_mhz : request->reference_uv;
    printf("dvmcal: CH%u %s %" PRIu32 " %s: waiting for result\n",
        request->channel, self ? "self" : "ext", target, self ? "mHz" : "uV");
#if !defined(__NuttX__) || defined(CONFIG_FILE_STREAM)
    fflush(stdout);
#endif
    struct dvm_cal_report report;
    int ret = dvm_cal_local_command(request, &report);
    if (ret < 0)
        return command_error(ret, true);
    const char* reason = (unsigned int)report.reason < sizeof(reasons) / sizeof(reasons[0])
        ? reasons[report.reason]
        : "unknown calibration status";
    if (self) {
        if (report.reason == DVM_CAL_ZERO_REQUIRED)
            reason = "complete low-rate x1 external zero and gain calibration first";
        printf("dvmcal: self %s reason=%u (%s)\n",
            report.reason == DVM_CAL_OK ? "saved" : "failed", report.reason, reason);
        return report.reason != DVM_CAL_OK;
    }
    unsigned int gain = (report.context >> 2) & 3u;
    for (int ch = 0; ch < 2; ch++) {
        if (report.raw_code[ch] != INT32_MIN)
            printf("CH%d: %" PRId32 " (raw ADC code)\n", ch, report.raw_code[ch]);
        if ((report.context & (1u << ch)) && gain < sizeof(gains) / sizeof(gains[0]))
            printf("CH%d %s: %s\n", ch, gains[gain], reason);
    }
    printf("dvmcal: %s\n", reason);
    return report.reason != DVM_CAL_OK;
}

static int run_update(const struct dvm_cal_request* request, const char* success)
{
    int ret = dvm_cal_local_command(request, NULL);
    if (ret < 0)
        return command_error(ret, true);
    puts(success);
    return 0;
}

int dvmcal_main(int argc, char* argv[])
{
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        usage();
        return 0;
    }
    struct dvm_cal_request request = { .gain = DVM_CAL_GAIN_AUTO };
    const char* error = parse_request(argc, argv, &request);
    if (error) {
        printf("dvmcal: %s\n", error);
        usage();
        return 1;
    }

    switch (request.op) {
    case DVM_CMD_GET_CALIBRATION:
        return list_external(&request);
    case DVM_CMD_GET_SELF_CAL:
        return list_self(&request);
    case DVM_CMD_GET_SELF_RATES:
        return list_rates(request.channel);
    case DVM_CMD_CALIBRATE:
    case DVM_CMD_SELF_CAL:
        return run_calibration(&request);
    case DVM_CMD_CLEAR_SELF_CAL:
        return run_update(&request, "dvmcal: self clear saved");
    case DVM_CMD_MANAGE_CAL:
        return run_update(&request, "dvmcal: user calibration updated and saved");
    default:
        return command_error(-EINVAL, false);
    }
}
