/*
 * The service registry's locator (bsd/dev/board/soc/servreg.c): the table it makes of the firmware's description files, and its answers.
 *
 *   servreg_test SCENARIO
 */
#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define MODEM_HAS_FILES
#include "modem_service_model.h"
#include "board/servreg.c"

/* the files of /fw/image that there are, without a zero at their end, as files are */
static struct { const char *name, *text; } files[4];

bool
darwin_firmware_read(struct darwin_firmware *file, const char *root __unused, const char *name, uint64_t most)
{
	*file = (struct darwin_firmware){ 0 };
	for (unsigned f = 0; f < 4; f++) {
		if (files[f].name != NULL && strcmp(name, files[f].name) == 0) {
			uint8_t *data = kalloc_data(strlen(files[f].text), 0);

			memcpy(data, files[f].text, strlen(files[f].text));
			*file = (struct darwin_firmware){ .data = data, .size = strlen(files[f].text), .ours = true };
			return file->size <= most;
		}
	}
	return false;
}

#define MODEM_FILE "{\n  \"sr_version\": { \"major\": 1 },\n  \"sr_domain\": { \"soc\": \"msm\", \"domain\": \"modem\",\n" \
	"    \"subdomain\": \"root_pd\", \"qmi_instance_id\": 180 },\n  \"sr_service\": [\n" \
	"    { \"provider\": \"tms\", \"service\": \"servreg\", \"service_data_valid\": 0 },\n" \
	"    { \"provider\": \"gps\", \"service\": \"gps_service\" }\n  ]\n}\n"
#define AUDIO_FILE "{\"soc\":\"msm\",\"domain\":\"adsp\",\"subdomain\":\"root_pd\",\"qmi_instance_id\":74," \
	"\"sr_service\":[{\"provider\":\"tms\",\"service\":\"servreg\"}]}"

/* a question, its name as a TLV of so many bytes; the answer is the last thing sent */
static void
ask(uint16_t id, const char *name)
{
	uint8_t question[256];
	struct qmi_writer w;

	qmi_write_begin(&w, question, sizeof(question), QMI_REQUEST, 0x55aa, id);
	if (name != NULL) {
		qmi_write_open(&w, SERVREG_TLV_NAME);
		qmi_write_bytes(&w, name, strlen(name));
		qmi_write_close(&w);
	}
	sent_count = 0;
	servreg_receive(NULL, NODE, MODEM_PORT, question, qmi_write_end(&w));
}

static struct qmi_message
answer(uint16_t id, uint16_t result_wanted)
{
	struct qmi_message m = { 0 };
	uint16_t result = 9, error = 9;

	CHECK(sent_count == 1 && qmi_message_read(&m, sent[0].data, sent[0].length) && m.kind == QMI_RESPONSE && m.id == id &&
	    m.transaction == 0x55aa, "an answer to it");
	CHECK(qmi_message_result(&m, &result, &error) && result == result_wanted, "its result %u", result);
	return m;
}

static void
begin(void)
{
	darwin_servreg_load();
	CHECK(held == 0, "the files given back");
	CHECK(darwin_servreg_start(&router) && offered_service == 64 && offered_instance == 257, "the service is offered");
}

/* two domains with one service, one with another */
static void
asked(void)
{
	static const uint8_t both[] = { 2, 17, 'm', 's', 'm', '/', 'm', 'o', 'd', 'e', 'm', '/', 'r', 'o', 'o', 't', '_', 'p', 'd', 180, 0, 0, 0,
		0, 0, 0, 0, 0, 16, 'm', 's', 'm', '/', 'a', 'd', 's', 'p', '/', 'r', 'o', 'o', 't', '_', 'p', 'd', 74, 0, 0, 0, 0, 0, 0, 0, 0 };
	struct qmi_message m;
	const uint8_t *list;
	uint64_t total = 9;
	uint16_t size = 0;

	files[0].name = "image/modemr.jsn";
	files[0].text = MODEM_FILE;
	files[1].name = "image/adspr.jsn";
	files[1].text = AUDIO_FILE;
	begin();
	CHECK(servreg_maps == 3, "three services: %u", servreg_maps);
	ask(SERVREG_GET_DOMAIN_LIST, "tms/servreg");
	m = answer(SERVREG_GET_DOMAIN_LIST, 0);
	list = qmi_message_tlv(&m, SERVREG_TLV_DOMAINS, &size);
	CHECK(qmi_message_number(&m, SERVREG_TLV_TOTAL, 2, &total) && total == 2, "two of them");
	CHECK(list != NULL && size == sizeof(both) && memcmp(list, both, size) == 0, "the list, %u bytes", size);
	ask(SERVREG_GET_DOMAIN_LIST, "gps/gps_service");
	m = answer(SERVREG_GET_DOMAIN_LIST, 0);
	CHECK(qmi_message_number(&m, SERVREG_TLV_TOTAL, 2, &total) && total == 1, "one");
	/* nobody's: none, and no list */
	ask(SERVREG_GET_DOMAIN_LIST, "nobody/nothing");
	m = answer(SERVREG_GET_DOMAIN_LIST, 0);
	CHECK(qmi_message_number(&m, SERVREG_TLV_TOTAL, 2, &total) && total == 0 && qmi_message_tlv(&m, SERVREG_TLV_DOMAINS, &size) == NULL, "none");
	ask(SERVREG_GET_DOMAIN_LIST, NULL);
	(void)answer(SERVREG_GET_DOMAIN_LIST, 0);
	/* a failure is written down; a message this does not know is refused; an answer of the modem's is not a question */
	ask(SERVREG_PFR, "msm/modem/\x1b[2Jroot_pd");
	(void)answer(SERVREG_PFR, 0);
	CHECK(strstr(told, "a failure of \"msm/modem/?[2Jroot_pd\"") != NULL, "said, and fit for the log");
	ask(0x7777, "x");
	(void)answer(0x7777, 1);
	sent_count = 0;
	servreg_receive(NULL, NODE, MODEM_PORT, "\2\0\0\x21\0\0\0", 7);
	servreg_receive(NULL, NODE, MODEM_PORT, "\0\0\0\x21\0\x9\0", 7);
	CHECK(sent_count == 0 && darwin_servreg_questions() == 6, "%u questions", darwin_servreg_questions());
	darwin_servreg_stop();
	CHECK(ports_open() == 0, "over");
}

/* files that are not what they should be */
static void
odd_files(void)
{
	static char cut[sizeof(MODEM_FILE)], many[8192];
	struct qmi_message m;
	uint64_t total = 0;
	uint16_t size = 0;

	/* cut at every place: never read past, never more than what is whole */
	files[0].name = "image/modemr.jsn";
	files[0].text = cut;
	for (size_t n = 1; n < sizeof(MODEM_FILE); n++) {
		memcpy(cut, MODEM_FILE, n);
		cut[n] = 0;
		told[0] = 0;
		darwin_servreg_load();
		CHECK(servreg_maps <= 2 && held == 0, "cut at %zu: %u", n, servreg_maps);
	}
	files[0].text = "[1, 2, 3]";
	told[0] = 0;
	darwin_servreg_load();
	CHECK(servreg_maps == 0 && strstr(told, "not of the shape") != NULL, "another shape");
	/* more services of one name than the table has room for, all of them in one answer */
	strcpy(many, "{\"soc\":\"msm\",\"domain\":\"a_domain_of_twenty_three\",\"subdomain\":\"a_subdomain_of_twentythree\",\"qmi_instance_id\":1,");
	for (unsigned i = 0; i < 40; i++) {
		strcat(many, "{\"provider\":\"p\",\"service\":\"s\"},");
	}
	files[0].text = many;
	begin();
	CHECK(servreg_maps == 32, "as many as there is room for: %u", servreg_maps);
	ask(SERVREG_GET_DOMAIN_LIST, "p/s");
	m = answer(SERVREG_GET_DOMAIN_LIST, 0);
	CHECK(qmi_message_number(&m, SERVREG_TLV_TOTAL, 2, &total) && total == 32, "all of them");
	CHECK(qmi_message_tlv(&m, SERVREG_TLV_DOMAINS, &size) != NULL && size == 1 + 32 * (1 + 47 + 9), "in one answer: %u bytes", size);
	darwin_servreg_stop();
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "asked", asked }, { "odd_files", odd_files },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-18s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
