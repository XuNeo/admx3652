#include "cal/local.h"
#include "rate.h"

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int dvmcal_main(int argc, char* argv[]);

static struct dvm_cal_request calls[3 * (DVM_CAL_MAX_POINTS + 1)];
static unsigned int call_count;
static unsigned int fail_call;
static int command_error;
static uint8_t self_count;
static struct dvm_cal_report report;
static char output[16384];
static unsigned int tests;
static FILE* capture_output;
static bool saw_wait_before_call;

int dvm_cal_local_command(const struct dvm_cal_request* request,
    void* body)
{
    assert(call_count < sizeof(calls) / sizeof(calls[0]));
    calls[call_count++] = *request;
    if (request->op == DVM_CMD_CALIBRATE || request->op == DVM_CMD_SELF_CAL) {
        /* stdout was redirected to this file. A flushed waiting message is
         * observable here, before the stub returns a calibration result.
         */
        saw_wait_before_call = lseek(fileno(capture_output), 0, SEEK_CUR) > 0;
    }
    if (call_count == fail_call)
        return command_error;

    if (request->op == DVM_CMD_CALIBRATE || request->op == DVM_CMD_SELF_CAL) {
        assert(body);
        *(struct dvm_cal_report*)body = report;
    } else if (request->op == DVM_CMD_MANAGE_CAL || request->op == DVM_CMD_CLEAR_SELF_CAL) {
        assert(!body);
    } else {
        assert(body);
        uint8_t* bytes = body;
        if (request->op == DVM_CMD_GET_CALIBRATION) {
            memset(body, 0, DVM_CAL_SNAPSHOT_SIZE);
            bytes[0] = 3;
            dvm_put_le24(bytes + 1, 123);
            dvm_put_le24(bytes + 4, 456);
            dvm_put_le32(bytes + 7, 2000009);
        } else if (request->op == DVM_CMD_GET_CAL_POINT) {
            assert(request->value < DVM_CAL_MAX_POINTS);
            memset(body, 0, DVM_CAL_POINT_SIZE);
            if (request->value == 2) {
                dvm_put_le24(bytes, 321);
                dvm_put_le32(bytes + 3, 1000001);
            }
        } else {
            assert(request->op == DVM_CMD_GET_SELF_CAL);
            if (request->value == UINT8_MAX) {
                memset(body, 0, DVM_CAL_SNAPSHOT_SIZE);
                dvm_put_le32(bytes, self_count ? request->rate_mhz : 0);
                bytes[8] = self_count != 0;
                bytes[9] = self_count;
            } else {
                assert(request->value < self_count);
                memset(body, 0, DVM_CAL_POINT_SIZE);
                dvm_put_le32(bytes, 1000 + request->value);
                dvm_put_le32(bytes + 4, 2000 + request->value);
            }
        }
    }
    return 0;
}

static void reset(void)
{
    call_count = 0;
    saw_wait_before_call = false;
    fail_call = 0;
    command_error = 0;
    self_count = 10;
    report = (struct dvm_cal_report) {
        .raw_code = { INT32_MIN, INT32_MIN },
        .reason = DVM_CAL_OK,
    };
}

static int invoke(const char* const args[])
{
    char* argv[16];
    int argc = 0;
    while (args[argc]) {
        assert(argc < (int)(sizeof(argv) / sizeof(argv[0])) - 1);
        argv[argc] = (char*)args[argc];
        argc++;
    }
    argv[argc] = NULL;
    assert(fflush(stdout) == 0);
    int saved = dup(STDOUT_FILENO);
    FILE* capture = tmpfile();
    assert(saved >= 0 && capture);
    assert(dup2(fileno(capture), STDOUT_FILENO) >= 0);
    capture_output = capture;
    int ret = dvmcal_main(argc, argv);
    assert(fflush(stdout) == 0);
    assert(dup2(saved, STDOUT_FILENO) >= 0);
    assert(close(saved) == 0);
    rewind(capture);
    size_t size = fread(output, 1, sizeof(output) - 1, capture);
    assert(!ferror(capture));
    assert(size < sizeof(output) - 1);
    output[size] = '\0';
    assert(fclose(capture) == 0);
    tests++;
    return ret;
}

#define RUN(...) invoke((const char* const[]) { "dvmcal", __VA_ARGS__, NULL })

static void has_output(const char* text)
{
    if (!strstr(output, text)) {
        fprintf(stderr, "expected output [%s], got [%s]\n", text, output);
        assert(false);
    }
}

static void test_requests(void)
{
    static const struct {
        const char* args[10];
        uint8_t op;
        uint8_t channel;
        uint8_t gain;
        uint8_t action;
        uint8_t value;
        uint32_t reference;
        const char* message;
    } cases[] = {
        { { "dvmcal", "0", "ext", "0" }, DVM_CMD_CALIBRATE, 0,
            DVM_CAL_GAIN_AUTO, 0, 0, 0, "saved" },
        { { "dvmcal", "1", "ext", "0", "--gain", "x1" }, DVM_CMD_CALIBRATE, 1,
            DVM_WIRE_GAIN_X1, 0, 0, 0, "saved" },
        { { "dvmcal", "ch1", "ext", "2.000009" }, DVM_CMD_CALIBRATE, 1,
            DVM_CAL_GAIN_AUTO, 0, 0, 2000009, "saved" },
        { { "dvmcal", "1", "ext", "1.000001", "--gain", "x1" },
            DVM_CMD_CALIBRATE, 1, DVM_WIRE_GAIN_X1, 0, 0, 1000001, "saved" },
        { { "dvmcal", "0", "ext", ".123456000", "--gain", "x10" },
            DVM_CMD_CALIBRATE, 0, DVM_WIRE_GAIN_X10, 0, 0, 123456, "saved" },
        { { "dvmcal", "0", "ext", "10.000000", "--gain", "x0.1" },
            DVM_CMD_CALIBRATE, 0, DVM_WIRE_GAIN_X0P1, 0, 0, 10000000, "saved" },
        { { "dvmcal", "ch0", "ext", "clear" }, DVM_CMD_MANAGE_CAL, 0,
            DVM_CAL_GAIN_AUTO, DVM_CAL_CLEAR, 0, 0, "updated and saved" },
        { { "dvmcal", "1", "ext", "clear", "--gain", "x10", "--inl-only" },
            DVM_CMD_MANAGE_CAL, 1, DVM_WIRE_GAIN_X10, DVM_CAL_CLEAR, 1, 0,
            "updated and saved" },
        { { "dvmcal", "0", "ext", "clear", "--inl-only", "--gain", "x1" },
            DVM_CMD_MANAGE_CAL, 0, DVM_WIRE_GAIN_X1, DVM_CAL_CLEAR, 1, 0,
            "updated and saved" },
        { { "dvmcal", "0", "ext", "clear", "--inl-only" },
            DVM_CMD_MANAGE_CAL, 0, DVM_CAL_GAIN_AUTO, DVM_CAL_CLEAR, 1, 0,
            "updated and saved" },
        { { "dvmcal", "1", "ext", "delete", "7", "--gain", "x0.1" },
            DVM_CMD_MANAGE_CAL, 1, DVM_WIRE_GAIN_X0P1, DVM_CAL_DELETE, 7, 0,
            "updated and saved" },
        { { "dvmcal", "0", "ext", "delete", "0", "--gain", "x1" },
            DVM_CMD_MANAGE_CAL, 0, DVM_WIRE_GAIN_X1, DVM_CAL_DELETE, 0, 0,
            "updated and saved" },
        { { "dvmcal", "0", "self", "60" }, DVM_CMD_SELF_CAL, 0,
            DVM_CAL_GAIN_AUTO, 0, 0, 60000, "self saved" },
        { { "dvmcal", "0", "self", "59.92" }, DVM_CMD_SELF_CAL, 0,
            DVM_CAL_GAIN_AUTO, 0, 0, 59920, "self saved" },
        { { "dvmcal", "1", "self", "397.5" }, DVM_CMD_SELF_CAL, 1,
            DVM_CAL_GAIN_AUTO, 0, 0, 397500, "self saved" },
        { { "dvmcal", "0", "self", "59.920000" }, DVM_CMD_SELF_CAL, 0,
            DVM_CAL_GAIN_AUTO, 0, 0, 59920, "self saved" },
        { { "dvmcal", "0", "self", "50.001" }, DVM_CMD_SELF_CAL, 0,
            DVM_CAL_GAIN_AUTO, 0, 0, 50001, "self saved" },
        { { "dvmcal", "0", "self", "59" }, DVM_CMD_SELF_CAL, 0,
            DVM_CAL_GAIN_AUTO, 0, 0, 59000, "self saved" },
        { { "dvmcal", "0", "self", "1000.0" }, DVM_CMD_SELF_CAL, 0,
            DVM_CAL_GAIN_AUTO, 0, 0, 1000000, "self saved" },
        { { "dvmcal", "0", "self", "12500.000" }, DVM_CMD_SELF_CAL, 0,
            DVM_CAL_GAIN_AUTO, 0, 0, 12500000, "self saved" },
        { { "dvmcal", "ch1", "self", "12500" }, DVM_CMD_SELF_CAL, 1,
            DVM_CAL_GAIN_AUTO, 0, 0, 12500000, "self saved" },
        { { "dvmcal", "1", "self", "1000" }, DVM_CMD_SELF_CAL, 1,
            DVM_CAL_GAIN_AUTO, 0, 0, 1000000, "self saved" },
        { { "dvmcal", "ch0", "self", "clear" }, DVM_CMD_CLEAR_SELF_CAL, 0,
            DVM_CAL_GAIN_AUTO, 0, 0, 0, "self clear saved" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        reset();
        int ret = invoke(cases[i].args);
        if (ret != 0)
            fprintf(stderr, "valid request %zu failed: %s", i, output);
        assert(ret == 0 && call_count == 1);
        assert(calls[0].op == cases[i].op);
        assert(calls[0].channel == cases[i].channel);
        assert(calls[0].gain == cases[i].gain);
        assert(calls[0].action == cases[i].action);
        assert(calls[0].value == cases[i].value);
        if (calls[0].op == DVM_CMD_SELF_CAL)
            assert(calls[0].rate_mhz == cases[i].reference);
        else
            assert(calls[0].reference_uv == cases[i].reference);
        has_output(cases[i].message);
    }
}

static void test_lists(void)
{
    reset();
    assert(RUN("ch1", "ext", "list") == 0);
    assert(call_count == 3 * (DVM_CAL_MAX_POINTS + 1));
    for (uint8_t gain = 0; gain < 3; gain++) {
        unsigned int first = gain * (DVM_CAL_MAX_POINTS + 1);
        assert(calls[first].op == DVM_CMD_GET_CALIBRATION);
        for (unsigned int i = first; i < first + DVM_CAL_MAX_POINTS + 1; i++) {
            assert(calls[i].channel == 1 && calls[i].gain == gain);
            if (i != first) {
                assert(calls[i].op == DVM_CMD_GET_CAL_POINT);
                assert(calls[i].value == i - first - 1);
            }
        }
    }
    has_output("CH1 x1: zero=1 valid=1 code=123 reference=456 reference_uv=2000009");
    has_output("CH1 x0.1:");
    has_output("CH1 x10:");
    has_output("point 2: code=321 uv=1000001");

    reset();
    assert(RUN("0", "ext", "list", "--gain", "x10") == 0);
    assert(call_count == DVM_CAL_MAX_POINTS + 1);
    for (unsigned int i = 0; i < call_count; i++)
        assert(calls[i].channel == 0 && calls[i].gain == DVM_WIRE_GAIN_X10);
    has_output("CH0 x10:");

    reset();
    assert(RUN("1", "self", "list", "1000") == 0);
    assert(call_count == 11 && calls[0].value == UINT8_MAX);
    for (unsigned int i = 0; i < call_count; i++) {
        assert(calls[i].op == DVM_CMD_GET_SELF_CAL && calls[i].channel == 1);
        if (i)
            assert(calls[i].value == i - 1);
    }
    has_output("CH1 self: queried_rate_mhz=1000000 rate_mhz=1000000 valid=1 points=10");
    has_output("point 9: high_q=1009 low_q=2009");

    reset();
    self_count = 0;
    assert(RUN("0", "self", "list") == 0 && call_count == dvm_rate_count());
    for (uint8_t i = 0; i < dvm_rate_count(); i++) {
        uint32_t canonical, actual;
        assert(dvm_rate_get(i, &canonical, &actual) == 0);
        assert(calls[i].rate_mhz == actual && calls[i].value == UINT8_MAX);
    }
    has_output("valid=0 points=0");
    reset();
    assert(RUN("0", "self", "clear", "59.92") == 0 && call_count == 1);
    assert(calls[0].rate_mhz == 59920);
    has_output("self clear saved");
}

static void test_invalid(void)
{
    reset();
    assert(RUN("--help") == 0);
    assert(call_count == 0);
    has_output("usage: dvmcal CHAN ext VOLTS");
    has_output("self list|clear [ACTUAL_RATE]");

    static const struct {
        const char* args[12];
        const char* message;
    } cases[] = {
        { { "dvmcal" }, "usage:" },
        { { "dvmcal", "0" }, "usage:" },
        { { "dvmcal", "0", "ext" }, "usage:" },
        { { "dvmcal", "2", "ext", "0" }, "channel" },
        { { "dvmcal", "CH0", "ext", "0" }, "channel" },
        { { "dvmcal", "", "ext", "0" }, "channel" },
        { { "dvmcal", "ch", "ext", "0" }, "channel" },
        { { "dvmcal", "ch01", "ext", "0" }, "channel" },
        { { "dvmcal", "01", "ext", "0" }, "channel" },
        { { "dvmcal", "0", "0" }, "usage:" },
        { { "dvmcal", "0", "2.000009", "--gain", "x1" }, "ext or self" },
        { { "dvmcal", "0", "list" }, "usage:" },
        { { "dvmcal", "0", "clear" }, "usage:" },
        { { "dvmcal", "0", "delete", "0", "--gain", "x1" }, "ext or self" },
        { { "dvmcal", "0", "other", "0" }, "ext or self" },
        { { "dvmcal", "0", "ext", "" }, "voltage" },
        { { "dvmcal", "0", "ext", "." }, "voltage" },
        { { "dvmcal", "0", "ext", "-1" }, "voltage" },
        { { "dvmcal", "0", "ext", "+1" }, "voltage" },
        { { "dvmcal", "0", "ext", "1e0" }, "voltage" },
        { { "dvmcal", "0", "ext", "1 V" }, "voltage" },
        { { "dvmcal", "0", "ext", "10.000001" }, "voltage" },
        { { "dvmcal", "0", "ext", "0.0000001" }, "voltage" },
        { { "dvmcal", "0", "ext", "1.0000000001" }, "voltage" },
        { { "dvmcal", "0", "ext", "99999999999999999999" }, "voltage" },
        { { "dvmcal", "0", "ext", "0", "extra" }, "option" },
        { { "dvmcal", "0", "ext", "0", "--gain" }, "--gain" },
        { { "dvmcal", "0", "ext", "0", "--gain", "auto" }, "--gain" },
        { { "dvmcal", "0", "ext", "0", "--gain", "X1" }, "--gain" },
        { { "dvmcal", "0", "ext", "0", "--gain", "x1", "--gain", "x10" },
            "--gain" },
        { { "dvmcal", "0", "ext", "0", "--gain", "x1", "--gain", "x1" },
            "--gain" },
        { { "dvmcal", "0", "ext", "0", "--inl-only" }, "--inl-only" },
        { { "dvmcal", "0", "ext", "list", "--inl-only" }, "--inl-only" },
        { { "dvmcal", "0", "ext", "list", "--gain", "x1", "extra" }, "option" },
        { { "dvmcal", "0", "ext", "clear", "--inl-only", "--inl-only" },
            "--inl-only" },
        { { "dvmcal", "0", "ext", "clear", "--gain", "x1", "extra" }, "option" },
        { { "dvmcal", "0", "ext", "delete" }, "point ID" },
        { { "dvmcal", "0", "ext", "delete", "" }, "point ID" },
        { { "dvmcal", "0", "ext", "delete", "-1" }, "point ID" },
        { { "dvmcal", "0", "ext", "delete", "8" }, "point ID must be an integer from 0 to 7" },
        { { "dvmcal", "0", "ext", "delete", "1.0" }, "point ID" },
        { { "dvmcal", "0", "ext", "delete", "99999999999999999999" }, "point ID" },
        { { "dvmcal", "0", "ext", "delete", "0" }, "delete requires --gain" },
        { { "dvmcal", "0", "ext", "delete", "0", "--gain", "x1", "--inl-only" },
            "--inl-only" },
        { { "dvmcal", "0", "self" }, "usage:" },
        { { "dvmcal", "0", "self", "" }, "rate" },
        { { "dvmcal", "0", "self", "49.96" }, "rate" },
        { { "dvmcal", "0", "self", "50" }, "rate" },
        { { "dvmcal", "0", "self", "50.000" }, "rate" },
        { { "dvmcal", "0", "self", "0" }, "rate" },
        { { "dvmcal", "0", "self", "12501" }, "rate" },
        { { "dvmcal", "0", "self", "12500.001" }, "rate" },
        { { "dvmcal", "0", "self", "59.9201" }, "rate" },
        { { "dvmcal", "0", "self", "59.9200001" }, "rate" },
        { { "dvmcal", "0", "self", "99999999999999999999" }, "rate" },
        { { "dvmcal", "0", "self", "4294967355.92" }, "rate" },
        { { "dvmcal", "0", "self", "4294967.296" }, "rate" },
        { { "dvmcal", "0", "self", "." }, "rate" },
        { { "dvmcal", "0", "self", "59.92.0" }, "rate" },
        { { "dvmcal", "0", "self", "59.92SPS" }, "rate" },
        { { "dvmcal", "0", "self", " 59.92" }, "rate" },
        { { "dvmcal", "0", "self", "59.92 " }, "rate" },
        { { "dvmcal", "0", "self", "-1000" }, "rate" },
        { { "dvmcal", "0", "self", "+1000" }, "rate" },
        { { "dvmcal", "0", "self", "1e3" }, "rate" },
        { { "dvmcal", "0", "self", "clear", "--gain", "x1" }, "self" },
        { { "dvmcal", "0", "self", "list", "1000", "2000" }, "self" },
        { { "dvmcal", "0", "self", "1000", "--inl-only" }, "self" },
        { { "dvmcal", "0", "self", "delete" }, "rate" },
        { { "dvmcal", "2", "self", "rates" }, "channel" },
        { { "dvmcal", "0", "self", "rates", "--gain", "x1" }, "self" },
        { { "dvmcal", "0", "self", "rates", "--inl-only" }, "self" },
        { { "dvmcal", "0", "self", "rates", "1000" }, "self" },
        { { "dvmcal", "0", "self", "rates", "list" }, "self" },
        { { "dvmcal", "0", "ext", "rates" }, "voltage" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        reset();
        assert(invoke(cases[i].args) != 0);
        assert(call_count == 0);
        has_output(cases[i].message);
        has_output("usage: dvmcal CHAN ext");
    }
}

static void test_rates(void)
{
    static const char* const channels[] = { "0", "1", "ch0", "ch1" };
    uint8_t count = dvm_rate_count();
    assert(count > 0);
    for (size_t ch = 0; ch < sizeof(channels) / sizeof(channels[0]); ch++) {
        reset();
        fail_call = 1;
        command_error = -ENODEV; /* Discovery must also work with no service. */
        assert(RUN(channels[ch], "self", "rates") == 0);
        assert(call_count == 0);

        char line[96];
        int size = snprintf(line, sizeof(line), "CH%u self rates: count=%u\n",
            (unsigned int)(ch & 1), count);
        assert(size > 0 && (size_t)size < sizeof(line));
        assert(strncmp(output, line, (size_t)size) == 0);
        const char* next = output + size;
        for (uint8_t i = 0; i < count; i++) {
            uint32_t request_mhz;
            uint32_t actual_mhz;
            assert(dvm_rate_get(i, &request_mhz, &actual_mhz) == 0);
            size = snprintf(line, sizeof(line),
                "  rate %u: request_mhz=%" PRIu32 " actual_mhz=%" PRIu32 "\n",
                i, request_mhz, actual_mhz);
            assert(size > 0 && (size_t)size < sizeof(line));
            assert(strncmp(next, line, (size_t)size) == 0);
            next += size;
        }
        assert(*next == '\0');
    }
}

static void test_errors(void)
{
    static const struct {
        int error;
        const char* message;
    } errors[] = {
        { -ENODEV, "dvm_service is not running" },
        { -EBUSY, "another calibration is pending or running" },
        { -ENOMEM, "not enough memory" },
        { -EINVAL, "invalid gain, operation, point ID or actual rate" },
        { -ENOENT, "invalid gain, operation, point ID or actual rate" },
        { -ETIMEDOUT, "save status unknown" },
        { -EIO, "save status unknown" },
    };
    for (size_t i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
        reset();
        fail_call = 1;
        command_error = errors[i].error;
        assert(RUN("0", "ext", "2.000009") != 0 && call_count == 1);
        has_output(errors[i].message);
        assert(!strstr(output, "saved"));
    }

    static const struct {
        const char* args[8];
        unsigned int fail;
    } cases[] = {
        { { "dvmcal", "0", "ext", "clear" }, 1 },
        { { "dvmcal", "0", "ext", "delete", "1", "--gain", "x1" }, 1 },
        { { "dvmcal", "0", "ext", "list" }, 1 },
        { { "dvmcal", "0", "ext", "list" }, 3 },
        { { "dvmcal", "0", "self", "1000" }, 1 },
        { { "dvmcal", "0", "self", "clear" }, 1 },
        { { "dvmcal", "0", "self", "list" }, 1 },
        { { "dvmcal", "0", "self", "list" }, 3 },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        reset();
        fail_call = cases[i].fail;
        command_error = -EIO;
        assert(invoke(cases[i].args) != 0 && call_count == fail_call);
        has_output("error");
        assert(!strstr(output, "saved"));
    }

    reset();
    report.reason = DVM_CAL_ZERO_REQUIRED;
    report.context = 2 | (DVM_WIRE_GAIN_X10 << 2);
    report.raw_code[1] = 12345;
    assert(RUN("1", "ext", "0.200009") != 0);
    has_output("CH1: 12345 (raw ADC code)");
    has_output("CH1 x10: calibrate zero first");
    assert(!strstr(output, "CH0:") && !strstr(output, "saved"));

    reset();
    report.reason = (enum dvm_cal_reason)255;
    report.context = 15;
    assert(RUN("0", "ext", "0") != 0);
    has_output("unknown calibration status");

    reset();
    report.reason = DVM_CAL_STORAGE_ERROR;
    assert(RUN("0", "self", "1000") != 0);
    has_output("self failed reason=6");
    has_output("CH0 self 1000000 mHz: waiting for result");
    has_output("(storage error)");
    assert(saw_wait_before_call);
    assert(!strstr(output, "saved"));

    reset();
    report.reason = DVM_CAL_ZERO_REQUIRED;
    assert(RUN("0", "self", "1000") != 0);
    has_output("complete low-rate x1 external zero and gain calibration first");

    reset();
    fail_call = 1;
    command_error = -ETIMEDOUT;
    assert(RUN("0", "self", "list") != 0);
    has_output("timed out waiting for dvm_service");
    assert(!strstr(output, "save status"));
}

static void test_decimal_rates(void)
{
    char text[4096];
    for (uint8_t i = 0; i < dvm_rate_count(); i++) {
        uint32_t request_mhz;
        uint32_t actual_mhz;
        assert(dvm_rate_get(i, &request_mhz, &actual_mhz) == 0);
        int size = snprintf(text, sizeof(text), "%" PRIu32 ".%03" PRIu32,
            request_mhz / 1000, request_mhz % 1000);
        assert(size > 0 && (size_t)size < sizeof(text));
        reset();
        assert(RUN("0", "self", text) == 0 && call_count == 1);
        assert(calls[0].op == DVM_CMD_SELF_CAL);
        assert(calls[0].rate_mhz == request_mhz);
    }

    memset(text, '9', sizeof(text) - 1);
    text[sizeof(text) - 1] = '\0';
    reset();
    assert(RUN("0", "self", text) != 0 && call_count == 0);
    has_output("self rate");

    /* Leading zeros do not overflow either; significant digits set the rate. */
    memset(text, '0', sizeof(text) - 6);
    memcpy(text + sizeof(text) - 6, "59.92", 6);
    reset();
    assert(RUN("0", "self", text) == 0 && call_count == 1);
    assert(calls[0].rate_mhz == 59920);

    /* The front end validates the request, not its quantized actual rate. */
    reset();
    report.reason = DVM_CAL_INVALID_REFERENCE;
    assert(RUN("0", "self", "50.001") != 0 && call_count == 1);
    assert(calls[0].op == DVM_CMD_SELF_CAL && calls[0].rate_mhz == 50001);
    has_output("self failed reason=1");
    assert(!strstr(output, "saved") && !strstr(output, "usage:"));
}

int main(void)
{
    test_requests();
    test_lists();
    test_rates();
    test_invalid();
    test_errors();
    test_decimal_rates();
    printf("dvmcal main: %u cases PASS (local stub, no hardware)\n", tests);
    return 0;
}
