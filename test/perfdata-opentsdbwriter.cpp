// SPDX-FileCopyrightText: 2026 Icinga GmbH <https://icinga.com>
// SPDX-License-Identifier: GPL-3.0-or-later

#include <BoostTestTargetConfig.h>
#include "base/perfdatavalue.hpp"
#include "perfdata/opentsdbwriter.hpp"
#include "test/base-testloggerfixture.hpp"
#include "test/perfdata-perfdatawriterfixture.hpp"
#include "test/utils.hpp"

using namespace icinga;

BOOST_FIXTURE_TEST_SUITE(perfdata_opentsdbwriter, PerfdataWriterFixture<OpenTsdbWriter>,
	*boost::unit_test::label("perfdata")
	*boost::unit_test::label("network")
)

BOOST_AUTO_TEST_CASE(connect)
{
	ResumeWriter();

	ReceiveCheckResults(1, ServiceState::ServiceCritical);

	Accept();
	auto msg = GetDataUntil('\n');
	std::vector<std::string> splitMsg;
	boost::split(splitMsg, msg, boost::is_any_of(" "));

	// Just some basic sanity tests. It's not important to check if everything is entirely correct here.
	BOOST_REQUIRE_EQUAL(splitMsg.size(), 5);
	BOOST_REQUIRE_EQUAL(splitMsg[0], "put");
	BOOST_REQUIRE_EQUAL(splitMsg[1], "icinga.host.state");
	BOOST_REQUIRE_CLOSE(boost::lexical_cast<double>(splitMsg[2]), Utility::GetTime(), 1);
	BOOST_REQUIRE_EQUAL(splitMsg[3], "1");
	BOOST_REQUIRE_EQUAL(splitMsg[4], "host=h1");
	PauseWriter();
}

BOOST_AUTO_TEST_CASE(sanitize_control_characters)
{
	// Use $host.output$ here, because then we can cheaply check both macro sanitization and perfdata
	// label sanitization in one step and only with check results instead of creating new
	// host objects for the test.
	GetWriter()->SetHostTemplate(new Dictionary{
		{"metric", "icinga.$host.output$"},
		{"tags", new Dictionary{{"evil", "$host.output$"}}},
	});

	ResumeWriter();

	ReceiveCheckResults(1, ServiceState::ServiceCritical, [](const CheckResult::Ptr& cr) {
		cr->SetOutput("a.b c=d\nput injected 0 1 host=x:\r\x7f");
		cr->SetPerformanceData(new Array{new PerfdataValue{"lbl::x y\nput z 1 2 host=q", 42}});
	});

	Accept();

	auto checkLine = [](const std::string& line, const std::string& expectedMetric, const std::string& expectedValue) {
		std::vector<std::string> splitMsg;
		boost::split(splitMsg, line, boost::is_any_of(" "));
		BOOST_REQUIRE_EQUAL(splitMsg.size(), 6);
		BOOST_REQUIRE_EQUAL(splitMsg[0], "put");
		BOOST_REQUIRE_EQUAL(splitMsg[1], expectedMetric);
		if (!expectedValue.empty()) {
			BOOST_REQUIRE_EQUAL(splitMsg[3], expectedValue);
		}
		// Periods are kept in tag values, everything else is replaced by '_'.
		BOOST_REQUIRE_EQUAL(splitMsg[4], "evil=a.b_c_d_put_injected_0_1_host_x___");
		BOOST_REQUIRE_EQUAL(splitMsg[5], "host=h1");
	};

	std::string prefix{"icinga.a.b_c_d_put_injected_0_1_host_x___"};

	// The metadata metrics come first, followed by the perfdata metric.
	checkLine(GetDataUntil('\n'), prefix + ".state", "1");
	checkLine(GetDataUntil('\n'), prefix + ".state_type", "");
	checkLine(GetDataUntil('\n'), prefix + ".reachable", "");
	checkLine(GetDataUntil('\n'), prefix + ".downtime_depth", "");
	checkLine(GetDataUntil('\n'), prefix + ".acknowledgement", "");
	checkLine(GetDataUntil('\n'), prefix + ".lbl__x_y_put_z_1_2_host_q", "42");

	// No additional lines were injected, the next line is already from the "icinga.check" metrics.
	auto next = GetDataUntil('\n');
	BOOST_REQUIRE_EQUAL(next.substr(0, 17), "put icinga.check.");
	PauseWriter();
}

BOOST_AUTO_TEST_CASE(pause_with_pending_work)
{
	ResumeWriter();

	// Process check-results until the writer is stuck.
	BOOST_REQUIRE_MESSAGE(GetWriterStuck(10s), "Failed to get Writer stuck.");

	// Now stop reading and try to pause OpenTsdbWriter.
	PauseWriter();

	REQUIRE_LOG_MESSAGE("Connection stopped.", 10s);
	REQUIRE_LOG_MESSAGE("'OpenTsdbWriter' paused.", 10s);
}

BOOST_AUTO_TEST_SUITE_END()
