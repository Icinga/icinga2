// SPDX-FileCopyrightText: 2026 Icinga GmbH <https://icinga.com>
// SPDX-License-Identifier: GPL-2.0-or-later

#include <BoostTestTargetConfig.h>
#include "icinga/host.hpp"

using namespace icinga;

BOOST_AUTO_TEST_SUITE(base_configobject)

BOOST_AUTO_TEST_CASE(restore_unmodified_attribute_keeps_value)
{
	Host::Ptr host = new Host();
	BOOST_REQUIRE(host->GetEnableActiveChecks());

	host->RestoreAttribute("enable_active_checks");

	BOOST_CHECK(host->GetEnableActiveChecks());
	BOOST_CHECK(!host->IsAttributeModified("enable_active_checks"));
}

BOOST_AUTO_TEST_CASE(restore_modified_attribute_returns_original)
{
	Host::Ptr host = new Host();

	host->ModifyAttribute("enable_active_checks", false);
	BOOST_REQUIRE(!host->GetEnableActiveChecks());
	BOOST_REQUIRE(host->IsAttributeModified("enable_active_checks"));

	host->RestoreAttribute("enable_active_checks");

	BOOST_CHECK(host->GetEnableActiveChecks());
	BOOST_CHECK(!host->IsAttributeModified("enable_active_checks"));
}

BOOST_AUTO_TEST_CASE(restore_unmodified_parent_keeps_modified_child)
{
	Host::Ptr host = new Host();
	Dictionary::Ptr vars = new Dictionary();
	vars->Set("a", "original");
	host->SetVars(vars);
	host->ModifyAttribute("vars.a", "changed");

	host->RestoreAttribute("vars");

	BOOST_CHECK(host->GetVars()->Get("a") == "changed");
	BOOST_CHECK(host->IsAttributeModified("vars.a"));
}

BOOST_AUTO_TEST_CASE(restore_unmodified_dotted_attribute_keeps_version)
{
	Host::Ptr host = new Host();
	host->ModifyAttribute("vars.a", "changed");
	auto version = host->GetVersion();

	host->RestoreAttribute("vars.b");

	BOOST_CHECK(host->GetVersion() == version);
	BOOST_CHECK(host->GetVars()->Get("a") == "changed");
}

BOOST_AUTO_TEST_CASE(restore_dotted_attribute_with_missing_parent_throws)
{
	Host::Ptr host = new Host();
	host->ModifyAttribute("vars.a", "changed");

	BOOST_CHECK_THROW(host->RestoreAttribute("vars.x.y"), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(restore_parent_after_child_and_whole_field_modifications)
{
	Host::Ptr host = new Host();
	Dictionary::Ptr vars = new Dictionary();
	vars->Set("a", "original");
	host->SetVars(vars);
	host->ModifyAttribute("vars.a", "changed");
	Dictionary::Ptr replacement = new Dictionary();
	replacement->Set("a", "replaced");
	host->ModifyAttribute("vars", replacement);

	host->RestoreAttribute("vars");

	BOOST_CHECK(host->GetVars()->Get("a") == "changed");
	BOOST_CHECK(host->IsAttributeModified("vars.a"));
}

BOOST_AUTO_TEST_CASE(repeated_parent_restore_does_not_restore_leftover_child)
{
	Host::Ptr host = new Host();
	Dictionary::Ptr vars = new Dictionary();
	vars->Set("a", "original");
	host->SetVars(vars);
	Dictionary::Ptr replacement = new Dictionary();
	replacement->Set("a", "second");
	host->ModifyAttribute("vars", replacement);
	host->ModifyAttribute("vars.a", "third");

	host->RestoreAttribute("vars");
	BOOST_CHECK(host->GetVars()->Get("a") == "original");
	host->RestoreAttribute("vars");

	BOOST_CHECK(host->GetVars()->Get("a") == "original");
}

BOOST_AUTO_TEST_SUITE_END()
