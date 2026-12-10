// SPDX-FileCopyrightText: 2012 Icinga GmbH <https://icinga.com>
// SPDX-License-Identifier: GPL-2.0-or-later

#include "perfdata/gelfwriter.hpp"
#include "base/configtype.hpp"
#include "base/context.hpp"
#include "base/exception.hpp"
#include "base/json.hpp"
#include "base/logger.hpp"
#include "base/objectlock.hpp"
#include "base/perfdatavalue.hpp"
#include "base/statsfunction.hpp"
#include "base/stream.hpp"
#include "base/tlsutility.hpp"
#include "base/utility.hpp"
#include "icinga/checkcommand.hpp"
#include "icinga/compatutility.hpp"
#include "icinga/notification.hpp"
#include "icinga/service.hpp"
#include "perfdata/gelfwriter-ti.cpp"
#include <boost/algorithm/string/replace.hpp>
#include <utility>

using namespace icinga;

REGISTER_TYPE(GelfWriter);

REGISTER_STATSFUNCTION(GelfWriter, &GelfWriter::StatsFunc);

void GelfWriter::OnConfigLoaded()
{
	ObjectImpl<GelfWriter>::OnConfigLoaded();

	m_WorkQueue.SetName("GelfWriter, " + GetName());

	if (!GetEnableHa()) {
		Log(LogDebug, "GelfWriter")
			<< "HA functionality disabled. Won't pause connection: " << GetName();

		SetHAMode(HARunEverywhere);
	} else {
		SetHAMode(HARunOnce);
	}

	if (GetEnableTls()) {
		try {
			m_SslContext = MakeAsioSslContext(GetCertPath(), GetKeyPath(), GetCaPath());
		} catch (const std::exception& ex) {
			BOOST_THROW_EXCEPTION(ScriptError(
				"Cannot make SSL context for cert path: '" + GetCertPath() + "' key path: '" + GetKeyPath() +
					"' ca path: '" + GetCaPath() + "': " + DiagnosticInformation(ex, false),
				GetDebugInfo()
			));
		}
	}
}

void GelfWriter::StatsFunc(const Dictionary::Ptr& status, const Array::Ptr& perfdata)
{
	DictionaryData nodes;

	for (const GelfWriter::Ptr& gelfwriter : ConfigType::GetObjectsByType<GelfWriter>()) {
		size_t workQueueItems = gelfwriter->m_WorkQueue.GetLength();
		double workQueueItemRate = gelfwriter->m_WorkQueue.GetTaskCount(60) / 60.0;
		auto connection = gelfwriter->m_LockedConnection.load();

		nodes.emplace_back(gelfwriter->GetName(), new Dictionary({
			{ "work_queue_items", workQueueItems },
			{ "work_queue_item_rate", workQueueItemRate },
			{ "connected", connection && connection->IsConnected() },
			{ "source", gelfwriter->GetSource() }
		}));

		perfdata->Add(new PerfdataValue("gelfwriter_" + gelfwriter->GetName() + "_work_queue_items", workQueueItems));
		perfdata->Add(new PerfdataValue("gelfwriter_" + gelfwriter->GetName() + "_work_queue_item_rate", workQueueItemRate));
	}

	status->Set("gelfwriter", new Dictionary(std::move(nodes)));
}

void GelfWriter::Resume()
{
	ObjectImpl<GelfWriter>::Resume();

	Log(LogInformation, "GelfWriter")
		<< "'" << GetName() << "' resumed.";

	/* Register exception handler for WQ tasks. */
	m_WorkQueue.SetExceptionCallback([this](std::exception_ptr exp) { ExceptionHandler(std::move(exp)); });

	m_Connection = new PerfdataWriterConnection{this, GetHost(), GetPort(), m_SslContext, !GetInsecureNoverify()};
	m_LockedConnection.store(m_Connection);
	m_LastDataTs = Utility::GetTime();

	/* Register event handlers. */
	m_HandleCheckResults = Checkable::OnNewCheckResult.connect([this](const Checkable::Ptr& checkable,
		const CheckResult::Ptr& cr, const MessageOrigin::Ptr&) {
		CheckResultHandler(checkable, cr);
	});
	m_HandleNotifications = Checkable::OnNotificationSentToUser.connect([this](const Notification::Ptr&,
		const Checkable::Ptr& checkable, const User::Ptr&, const NotificationType& type, const CheckResult::Ptr& cr,
		const String& author, const String& commentText, const String& commandName, const MessageOrigin::Ptr&) {
		NotificationToUserHandler(checkable, type, cr, author, commentText, commandName);
	});
	m_HandleStateChanges = Checkable::OnStateChange.connect([this](const Checkable::Ptr& checkable,
		const CheckResult::Ptr& cr, StateType, const MessageOrigin::Ptr&) {
		StateChangeHandler(checkable, cr);
	});
}

/* Pause is equivalent to Stop, but with HA capabilities to resume at runtime. */
void GelfWriter::Pause()
{
	m_HandleCheckResults.disconnect();
	m_HandleNotifications.disconnect();
	m_HandleStateChanges.disconnect();

	std::promise<void> queueDonePromise;

	m_WorkQueue.Enqueue([&]() {
		queueDonePromise.set_value();
	}, PriorityLow);

	auto timeout = std::chrono::duration<double>{GetDisconnectTimeout()};
	m_Connection->CancelAfterTimeout(queueDonePromise.get_future(), timeout);

	m_WorkQueue.Join();

	Log(LogInformation, "GelfWriter")
		<< "'" << GetName() << "' paused.";

	ObjectImpl<GelfWriter>::Pause();
}

void GelfWriter::AssertOnWorkQueue()
{
	ASSERT(m_WorkQueue.IsWorkerThread());
}

void GelfWriter::ExceptionHandler(std::exception_ptr exp)
{
	Log(LogCritical, "GelfWriter") << "Exception during Graylog Gelf operation: " << DiagnosticInformation(exp, false);
	Log(LogDebug, "GelfWriter") << "Exception during Graylog Gelf operation: " << DiagnosticInformation(exp, true);
}

void GelfWriter::CheckResultHandler(const Checkable::Ptr& checkable, const CheckResult::Ptr& cr)
{
	if (IsPaused())
		return;

	Host::Ptr host;
	Service::Ptr service;
	tie(host, service) = GetHostService(checkable);

	Dictionary::Ptr fields = new Dictionary();

	if (service) {
		fields->Set("_service_name", service->GetShortName());
		fields->Set("_service_state", Service::StateToString(service->GetState()));
		fields->Set("_last_state", service->GetLastState());
		fields->Set("_last_hard_state", service->GetLastHardState());
	} else {
		fields->Set("_last_state", host->GetLastState());
		fields->Set("_last_hard_state", host->GetLastHardState());
	}

	fields->Set("_hostname", host->GetName());
	fields->Set("_type", "CHECK RESULT");
	fields->Set("_state", service ? Service::StateToString(service->GetState()) : Host::StateToString(host->GetState()));

	fields->Set("_current_check_attempt", checkable->GetCheckAttempt());
	fields->Set("_max_check_attempts", checkable->GetMaxCheckAttempts());

	fields->Set("_reachable", checkable->IsReachable());

	CheckCommand::Ptr checkCommand = checkable->GetCheckCommand();
	fields->Set("_check_command", checkCommand->GetName());

	auto ts = Utility::GetTime();
	if (m_LastDataTs < ts - GetLogDuration() - 30) {
		m_Connection->Disconnect();
	}

	m_WorkQueue.Enqueue([this, checkable, ts, cr, fields = std::move(fields)]() {
		m_LastDataTs = ts;
		if (m_Connection->IsStopped()) {
			if (!IsPaused() && ts >= Utility::GetTime() - GetLogDuration()) {
				m_Connection = new PerfdataWriterConnection{
					this, GetHost(), GetPort(), m_SslContext, !GetInsecureNoverify()
				};
				m_LockedConnection.store(m_Connection);
			} else {
				return;
			}
		}

		CONTEXT("GELF Processing check result for '" << checkable->GetName() << "'");

		Log(LogDebug, "GelfWriter")
			<< "Processing check result for '" << checkable->GetName() << "'";

		fields->Set("_latency", cr->CalculateLatency());
		fields->Set("_execution_time", cr->CalculateExecutionTime());
		fields->Set("short_message", CompatUtility::GetCheckResultOutput(cr));
		fields->Set("full_message", cr->GetOutput());
		fields->Set("_check_source", cr->GetCheckSource());

		if (GetEnableSendPerfdata()) {
			Array::Ptr perfdata = cr->GetPerformanceData();

			if (perfdata) {
				for (const Value& val : perfdata) {
					PerfdataValue::Ptr pdv;

					if (val.IsObjectType<PerfdataValue>())
						pdv = val;
					else {
						try {
							pdv = PerfdataValue::Parse(val);
						} catch (const std::exception&) {
							Log(LogWarning, "GelfWriter")
								<< "Ignoring invalid perfdata for checkable '"
								<< checkable->GetName() << "' and command '"
								<< checkable->GetCheckCommand()->GetName() << "' with value: " << val;
							continue;
						}
					}

					String escaped_key = pdv->GetLabel();
					boost::replace_all(escaped_key, " ", "_");
					boost::replace_all(escaped_key, ".", "_");
					boost::replace_all(escaped_key, "\\", "_");
					boost::algorithm::replace_all(escaped_key, "::", ".");

					fields->Set("_" + escaped_key, pdv->GetValue());

					if (!pdv->GetMin().IsEmpty())
						fields->Set("_" + escaped_key + "_min", pdv->GetMin());
					if (!pdv->GetMax().IsEmpty())
						fields->Set("_" + escaped_key + "_max", pdv->GetMax());
					if (!pdv->GetWarn().IsEmpty())
						fields->Set("_" + escaped_key + "_warn", pdv->GetWarn());
					if (!pdv->GetCrit().IsEmpty())
						fields->Set("_" + escaped_key + "_crit", pdv->GetCrit());

					if (!pdv->GetUnit().IsEmpty())
						fields->Set("_" + escaped_key + "_unit", pdv->GetUnit());
				}
			}
		}

		SendLogMessage(checkable, ComposeGelfMessage(fields, GetSource(), cr->GetExecutionEnd()));
	});
}

void GelfWriter::NotificationToUserHandler(const Checkable::Ptr& checkable, NotificationType notificationType,
	const CheckResult::Ptr& cr, const String& author, const String& commentText, const String& commandName)
{
	if (IsPaused())
		return;

	Host::Ptr host;
	Service::Ptr service;
	tie(host, service) = GetHostService(checkable);

	String notificationTypeString = Notification::NotificationTypeToStringCompat(notificationType); //TODO: Change that to our own types.

	String authorComment = "";

	if (notificationType == NotificationCustom || notificationType == NotificationAcknowledgement) {
		authorComment = author + ";" + commentText;
	}

	String output;
	double ts = Utility::GetTime();

	if (cr) {
		output = CompatUtility::GetCheckResultOutput(cr);
		ts = cr->GetExecutionEnd();
	}

	Dictionary::Ptr fields = new Dictionary();

	if (service) {
		fields->Set("_type", "SERVICE NOTIFICATION");
		//TODO: fix this to _service_name
		fields->Set("_service", service->GetShortName());
		fields->Set("short_message", output);
	} else {
		fields->Set("_type", "HOST NOTIFICATION");
		fields->Set("short_message", output);
	}

	fields->Set("_state", service ? Service::StateToString(service->GetState()) : Host::StateToString(host->GetState()));

	fields->Set("_hostname", host->GetName());
	fields->Set("_command", commandName);
	fields->Set("_notification_type", notificationTypeString);
	fields->Set("_comment", authorComment);
	fields->Set("_check_command", checkable->GetCheckCommand()->GetName());

	if (m_LastDataTs < ts - GetLogDuration() - 30) {
		m_Connection->Disconnect();
	}

	m_WorkQueue.Enqueue([this, checkable, ts, fields = std::move(fields)]() {
		m_LastDataTs = ts;
		if (m_Connection->IsStopped()) {
			if (!IsPaused() && ts >= Utility::GetTime() - GetLogDuration()) {
				m_Connection = new PerfdataWriterConnection{
					this, GetHost(), GetPort(), m_SslContext, !GetInsecureNoverify()
				};
				m_LockedConnection.store(m_Connection);
			} else {
				return;
			}
		}

		CONTEXT("GELF Processing notification to all users '" << checkable->GetName() << "'");

		Log(LogDebug, "GelfWriter")
			<< "Processing notification for '" << checkable->GetName() << "'";

		SendLogMessage(checkable, ComposeGelfMessage(fields, GetSource(), ts));
	});
}

void GelfWriter::StateChangeHandler(const Checkable::Ptr& checkable, const CheckResult::Ptr& cr)
{
	if (IsPaused())
		return;

	Host::Ptr host;
	Service::Ptr service;
	tie(host, service) = GetHostService(checkable);

	Dictionary::Ptr fields = new Dictionary();

	fields->Set("_state", service ? Service::StateToString(service->GetState()) : Host::StateToString(host->GetState()));
	fields->Set("_type", "STATE CHANGE");
	fields->Set("_current_check_attempt", checkable->GetCheckAttempt());
	fields->Set("_max_check_attempts", checkable->GetMaxCheckAttempts());
	fields->Set("_hostname", host->GetName());

	if (service) {
		fields->Set("_service_name", service->GetShortName());
		fields->Set("_service_state", Service::StateToString(service->GetState()));
		fields->Set("_last_state", service->GetLastState());
		fields->Set("_last_hard_state", service->GetLastHardState());
	} else {
		fields->Set("_last_state", host->GetLastState());
		fields->Set("_last_hard_state", host->GetLastHardState());
	}

	fields->Set("_check_command", checkable->GetCheckCommand()->GetName());
	fields->Set("short_message", CompatUtility::GetCheckResultOutput(cr));
	fields->Set("full_message", cr->GetOutput());
	fields->Set("_check_source", cr->GetCheckSource());

	auto ts = Utility::GetTime();
	if (m_LastDataTs < ts - GetLogDuration() - 30) {
		m_Connection->Disconnect();
	}

	m_WorkQueue.Enqueue([this, checkable, fields = std::move(fields), ts = cr->GetExecutionEnd()]() {
		m_LastDataTs = ts;
		if (m_Connection->IsStopped()) {
			if (!IsPaused() && ts >= Utility::GetTime() - GetLogDuration()) {
				m_Connection = new PerfdataWriterConnection{
					this, GetHost(), GetPort(), m_SslContext, !GetInsecureNoverify()
				};
				m_LockedConnection.store(m_Connection);
			} else {
				return;
			}
		}

		CONTEXT("GELF Processing state change '" << checkable->GetName() << "'");

		Log(LogDebug, "GelfWriter")
			<< "Processing state change for '" << checkable->GetName() << "'";

		SendLogMessage(checkable, ComposeGelfMessage(fields, GetSource(), ts));
	});
}

String GelfWriter::ComposeGelfMessage(const Dictionary::Ptr& fields, const String& source, double ts)
{
	fields->Set("version", "1.1");
	fields->Set("host", source);
	fields->Set("timestamp", ts);

	return JsonEncode(fields);
}

void GelfWriter::SendLogMessage(const Checkable::Ptr& checkable, const String& gelfMessage)
{
	AssertOnWorkQueue();

	std::ostringstream msgbuf;
	msgbuf << gelfMessage;
	msgbuf << '\0';

	auto log = msgbuf.str();

	try {
		Log(LogDebug, "GelfWriter")
			<< "Checkable '" << checkable->GetName() << "' sending message '" << log << "'.";

		m_Connection->Send(boost::asio::const_buffer{log.data(), log.length()});
	} catch (const PerfdataWriterConnection::Stopped& ex) {
		Log(LogDebug, "GelfWriter") << ex.what();
		return;
	}
}
