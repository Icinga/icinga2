// SPDX-FileCopyrightText: 2012 Icinga GmbH <https://icinga.com>
// SPDX-License-Identifier: GPL-2.0-or-later

#include "remote/apilistener.hpp"
#include "remote/apifunction.hpp"
#include "remote/configobjectutility.hpp"
#include "remote/jsonrpc.hpp"
#include "base/configtype.hpp"
#include "base/convert.hpp"
#include "base/dependencygraph.hpp"
#include "base/json.hpp"
#include "config/vmops.hpp"
#include "remote/configobjectslock.hpp"
#include <fstream>
#include <unordered_set>

using namespace icinga;

REGISTER_APIFUNCTION(UpdateObject, config, &ApiListener::ConfigUpdateObjectAPIHandler);
REGISTER_APIFUNCTION(DeleteObject, config, &ApiListener::ConfigDeleteObjectAPIHandler);

INITIALIZE_ONCE([]() {
	ConfigObject::OnActiveChanged.connect(&ApiListener::ConfigUpdateObjectHandler);
	ConfigObject::OnVersionChanged.connect(&ApiListener::ConfigUpdateObjectHandler);
});

void ApiListener::ConfigUpdateObjectHandler(const ConfigObject::Ptr& object, const Value& cookie)
{
	ApiListener::Ptr listener = ApiListener::GetInstance();

	if (!listener)
		return;

	if (object->IsActive()) {
		/* Sync object config */
		listener->UpdateConfigObject(object, cookie);
	} else if (!object->IsActive() && object->GetExtension("ConfigObjectDeleted")) {
		/* Delete object */
		listener->DeleteConfigObject(object, cookie);
	}
}

Value ApiListener::ConfigUpdateObjectAPIHandler(const MessageOrigin::Ptr& origin, const Dictionary::Ptr& params)
{
	/* check permissions */
	ApiListener::Ptr listener = ApiListener::GetInstance();

	if (!listener)
		return Empty;

	String objType = params->Get("type");
	String objName = params->Get("name");

	Endpoint::Ptr endpoint = origin->FromClient->GetEndpoint();

	String identity = origin->FromClient->GetIdentity();

	/* discard messages if the client is not configured on this node */
	if (!endpoint) {
		Log(LogNotice, "ApiListener")
			<< "Discarding 'config update object' message from '" << identity << "': Invalid endpoint origin (client not allowed).";
		return Empty;
	}

	Zone::Ptr endpointZone = endpoint->GetZone();

	/* discard messages if the sender is in a child zone */
	if (!Zone::GetLocalZone()->IsChildOf(endpointZone)) {
		Log(LogNotice, "ApiListener")
			<< "Discarding 'config update object' message"
			<< " from '" << identity << "' (endpoint: '" << endpoint->GetName() << "', zone: '" << endpointZone->GetName() << "')"
			<< " for object '" << objName << "' of type '" << objType << "'. Sender is in a child zone.";
		return Empty;
	}

	String objZone = params->Get("zone");

	if (!objZone.IsEmpty() && !Zone::GetByName(objZone)) {
		Log(LogNotice, "ApiListener")
			<< "Discarding 'config update object' message"
			<< " from '" << identity << "' (endpoint: '" << endpoint->GetName() << "', zone: '" << endpointZone->GetName() << "')"
			<< " for object '" << objName << "' of type '" << objType << "'. Objects zone '" << objZone << "' isn't known locally.";
		return Empty;
	}

	/* ignore messages if the endpoint does not accept config */
	if (!listener->GetAcceptConfig()) {
		Log(LogWarning, "ApiListener")
			<< "Ignoring config update"
			<< " from '" << identity << "' (endpoint: '" << endpoint->GetName() << "', zone: '" << endpointZone->GetName() << "')"
			<< " for object '" << objName << "' of type '" << objType << "'. '" << listener->GetName() << "' does not accept config.";
		return Empty;
	}

	/* update the object */
	double objVersion = params->Get("version");

	auto deletedVersion = listener->GetRuntimeObjectDeletionTs(objType, objName);
	if (deletedVersion >= objVersion) {
		Log(LogInformation, "ApiListener")
			<< "Ignoring config update for deleted object '" << objName << "' of type '" << objType << "' from '"
			<< identity << "' (endpoint: '" << endpoint->GetName() << "', zone: '" << endpointZone->GetName()
			<< "'): Object version " << std::fixed << objVersion << " is less recent than the deleted version "
			<< std::fixed << deletedVersion << ".";
		return Empty;
	}

	Log(LogNotice, "ApiListener")
		<< "Received config update for object '" << objName << "' of type " << objType
		<< ", version: " << std::fixed << objVersion;

	Type::Ptr ptype = Type::GetByName(objType);
	auto *ctype = dynamic_cast<ConfigType *>(ptype.get());

	if (!ctype) {
		// This never happens with icinga cluster endpoints, only with development errors.
		Log(LogCritical, "ApiListener")
			<< "Config type '" << objType << "' does not exist.";
		return Empty;
	}

	// Wait for the object name to become available for processing and block it immediately.
	// Doing so guarantees that only one (create/update/delete) cluster event or API request of a
	// given object is being processed at any given time.
	ObjectNameLock objectNameLock(ptype, objName);

	ConfigObject::Ptr object = ctype->GetObject(objName);

	String config = params->Get("config");

	bool newObject = false;

	if (!object && !config.IsEmpty()) {
		newObject = true;

		/* object does not exist, create it through the API */
		Array::Ptr errors = new Array();

		/*
		 * Create the config object through our internal API.
		 * IMPORTANT: Pass the origin to prevent cluster sync loops.
		 */
		if (!ConfigObjectUtility::CreateObject(ptype, objName, config, errors, nullptr, origin)) {
			Log(LogCritical, "ApiListener")
				<< "Could not create object '" << objName << "':";

			ObjectLock olock(errors);
			for (auto& error : errors) {
				Log(LogCritical, "ApiListener", error);
			}

			return Empty;
		}

		object = ctype->GetObject(objName);

		if (!object)
			return Empty;

		/* object was created, update its version */
		object->SetVersion(objVersion, false, origin);
	}

	if (!object)
		return Empty;

	/* update object attributes if version was changed or if this is a new object */
	if (!newObject && objVersion <= object->GetVersion()) {
		Log(LogNotice, "ApiListener")
			<< "Discarding config update"
			<< " from '" << identity << "' (endpoint: '" << endpoint->GetName() << "', zone: '" << endpointZone->GetName() << "')"
			<< " for object '" << object->GetName()
			<< "': Object version " << std::fixed << object->GetVersion()
			<< " is more recent than the received version " << std::fixed << objVersion << ".";

		return Empty;
	}

	Log(LogNotice, "ApiListener")
		<< "Processing config update"
		<< " from '" << identity << "' (endpoint: '" << endpoint->GetName() << "', zone: '" << endpointZone->GetName() << "')"
		<< " for object '" << object->GetName()
		<< "': Object version " << object->GetVersion()
		<< " is older than the received version " << objVersion << ".";

	Dictionary::Ptr modified_attributes = params->Get("modified_attributes");

	if (modified_attributes) {
		ObjectLock olock(modified_attributes);
		for (const Dictionary::Pair& kv : modified_attributes) {
			/* update all modified attributes
			 * but do not update the object version yet.
			 * This triggers cluster events otherwise.
			 */
			object->ModifyAttribute(kv.first, kv.second, false);
		}
	}

	/* check whether original attributes changed and restore them locally */
	Array::Ptr newOriginalAttributes = params->Get("original_attributes");
	Dictionary::Ptr objOriginalAttributes = object->GetOriginalAttributes();

	if (newOriginalAttributes && objOriginalAttributes) {
		std::vector<String> restoreAttrs;

		{
			ObjectLock xlock(objOriginalAttributes);
			for (const Dictionary::Pair& kv : objOriginalAttributes) {
				/* original attribute was removed, restore it */
				if (!newOriginalAttributes->Contains(kv.first))
					restoreAttrs.push_back(kv.first);
			}
		}

		for (const String& key : restoreAttrs) {
			/* do not update the object version yet. */
			object->RestoreAttribute(key, false);
		}
	}

	/* keep the object version in sync with the sender */
	object->SetVersion(objVersion, false, origin);

	return Empty;
}

Value ApiListener::ConfigDeleteObjectAPIHandler(const MessageOrigin::Ptr& origin, const Dictionary::Ptr& params)
{
	Log(LogNotice, "ApiListener")
		<< "Received config delete for object: " << JsonEncode(params);

	/* check permissions */
	ApiListener::Ptr listener = ApiListener::GetInstance();

	if (!listener)
		return Empty;

	String objType = params->Get("type");
	String objName = params->Get("name");

	Endpoint::Ptr endpoint = origin->FromClient->GetEndpoint();

	String identity = origin->FromClient->GetIdentity();

	if (!endpoint) {
		Log(LogNotice, "ApiListener")
			<< "Discarding 'config delete object' message from '" << identity << "': Invalid endpoint origin (client not allowed).";
		return Empty;
	}

	Zone::Ptr endpointZone = endpoint->GetZone();

	/* discard messages if the sender is in a child zone */
	if (!Zone::GetLocalZone()->IsChildOf(endpointZone)) {
		Log(LogNotice, "ApiListener")
			<< "Discarding 'config delete object' message"
			<< " from '" << identity << "' (endpoint: '" << endpoint->GetName() << "', zone: '" << endpointZone->GetName() << "')"
			<< " for object '" << objName << "' of type '" << objType << "'. Sender is in a child zone.";
		return Empty;
	}

	if (!listener->GetAcceptConfig()) {
		Log(LogWarning, "ApiListener")
			<< "Ignoring config delete"
			<< " from '" << identity << "' (endpoint: '" << endpoint->GetName() << "', zone: '" << endpointZone->GetName() << "')"
			<< " for object '" << objName << "' of type '" << objType << "'. '" << listener->GetName() << "' does not accept config.";
		return Empty;
	}

	/* delete the object */
	Type::Ptr ptype = Type::GetByName(objType);
	auto *ctype = dynamic_cast<ConfigType *>(ptype.get());

	if (!ctype) {
		// This never happens with icinga cluster endpoints, only with development errors.
		Log(LogCritical, "ApiListener")
			<< "Config type '" << objType << "' does not exist.";
		return Empty;
	}

	// Wait for the object name to become available for processing and block it immediately.
	// Doing so guarantees that only one (create/update/delete) cluster event or API request of a
	// given object is being processed at any given time.
	ObjectNameLock objectNameLock(ptype, objName);

	ConfigObject::Ptr object = ctype->GetObject(objName);

	// Check if the deletion is for an older object version
	double objVersion = params->Get("version");
	if (object && objVersion < object->GetVersion()) {
		Log(LogInformation, "ApiListener")
			<< "Ignoring 'config delete object' message"
			<< " from '" << identity << "' (endpoint: '" << endpoint->GetName() << "', zone: '" << endpointZone->GetName() << "')"
			<< " for object '" << object->GetName()
			<< "': Object version " << std::fixed << object->GetVersion()
			<< " is more recent than the deleted version " << std::fixed << objVersion << ".";

		return Empty;
	}

	/* We need to store the deletion timestamp even if no object exists, to protect against
	 * endpoints that try to sync back objects that would have been deleted by this message.
	 */
	listener->UpdateRuntimeObjectDeletionTs(objType, objName, objVersion);

	if (!object) {
		/* The object may potentially still have a file, if it was created during a reload and
		 * deleted on the peer which was missed by the old worker process. In that case the file
		 * was created but never read by this process.
		 */
		String path;

		try {
			path = ConfigObjectUtility::ComputeNewObjectConfigPath(ptype, objName);
		} catch (const std::exception& ex) {
			Log(LogWarning, "ApiListener")
				<< "Cannot compute config path for non-existent object '" << objName << "': " << ex.what();
		}

		if (!path.IsEmpty() && Utility::PathExists(path)) {
			Log(LogWarning, "ApiListener")
				<< "Removing orphaned config file '" << path << "' of non-existent object '" << objName << "' of type '"
				<< objType << "'.";
			Utility::Remove(path);
		} else {
			Log(LogNotice, "ApiListener")
				<< "Could not delete non-existent object '" << objName << "' with type '" << objType << "'.";
		}

		return Empty;
	}

	if (object->GetPackage() != "_api") {
		Log(LogCritical, "ApiListener")
			<< "Could not delete object '" << objName << "': Not created by the API.";
		return Empty;
	}

	Log(LogNotice, "ApiListener")
		<< "Processing config delete"
		<< " from '" << identity << "' (endpoint: '" << endpoint->GetName() << "', zone: '" << endpointZone->GetName() << "')"
		<< " for object '" << object->GetName() << "'.";

	Array::Ptr errors = new Array();

	/*
	 * Delete the config object through our internal API.
	 * IMPORTANT: Pass the origin to prevent cluster sync loops.
	 */
	if (!ConfigObjectUtility::DeleteObject(object, true, errors, nullptr, origin)) {
		Log(LogCritical, "ApiListener", "Could not delete object:");

		ObjectLock olock(errors);
		for (auto& error : errors) {
			Log(LogCritical, "ApiListener", error);
		}
	}

	return Empty;
}

void ApiListener::UpdateConfigObject(const ConfigObject::Ptr& object, const MessageOrigin::Ptr& origin,
	const JsonRpcConnection::Ptr& client)
{
	/* only send objects to zones which have access to the object */
	if (client) {
		Zone::Ptr target_zone = client->GetEndpoint()->GetZone();

		if (target_zone && !target_zone->CanAccessObject(object)) {
			Log(LogDebug, "ApiListener")
				<< "Not sending 'update config' message to unauthorized zone '" << target_zone->GetName() << "'"
				<< " for object: '" << object->GetName() << "'.";

			return;
		}
	}

	if (object->GetPackage() != "_api" && object->GetVersion() == 0)
		return;

	Dictionary::Ptr params = new Dictionary();

	Dictionary::Ptr message = new Dictionary({
		{ "jsonrpc", "2.0" },
		{ "method", "config::UpdateObject" },
		{ "params", params }
	});

	params->Set("name", object->GetName());
	params->Set("type", object->GetReflectionType()->GetName());
	params->Set("version", object->GetVersion());

	String zoneName = object->GetZoneName();

	if (!zoneName.IsEmpty())
		params->Set("zone", zoneName);

	if (object->GetPackage() == "_api") {
		std::ifstream fp(ConfigObjectUtility::GetExistingObjectConfigPath(object).CStr(), std::ifstream::binary);
		if (!fp)
			return;

		String content((std::istreambuf_iterator<char>(fp)), std::istreambuf_iterator<char>());
		params->Set("config", content);
	}

	Dictionary::Ptr original_attributes = object->GetOriginalAttributes();
	Dictionary::Ptr modified_attributes = new Dictionary();
	ArrayData newOriginalAttributes;

	if (original_attributes) {
		ObjectLock olock(original_attributes);
		for (const Dictionary::Pair& kv : original_attributes) {
			std::vector<String> tokens = kv.first.Split(".");

			Value value = object;
			for (const String& token : tokens) {
				value = VMOps::GetField(value, token);
			}

			modified_attributes->Set(kv.first, value);

			newOriginalAttributes.push_back(kv.first);
		}
	}

	params->Set("modified_attributes", modified_attributes);

	/* only send the original attribute keys */
	params->Set("original_attributes", new Array(std::move(newOriginalAttributes)));

#ifdef I2_DEBUG
	Log(LogDebug, "ApiListener")
		<< "Sent update for object '" << object->GetName() << "': " << JsonEncode(params);
#endif /* I2_DEBUG */

	if (client)
		client->SendMessage(message);
	else {
		Zone::Ptr target = static_pointer_cast<Zone>(object->GetZone());

		if (!target)
			target = Zone::GetLocalZone();

		RelayMessage(origin, target, message, false);
	}
}

/**
 * Syncs the specified object and its direct and indirect parents to the provided client
 * in topological order of their dependency graph recursively.
 *
 * Objects that the client does not have access to are skipped without going through their dependency graph.
 *
 * Please do not use this method to forward remote generated cluster updates; it should only be used to
 * send local updates to that specific non-nullptr client.
 *
 * @param object The config object you want to sync.
 * @param azone The zone of the client you want to send the update to.
 * @param client The JsonRpc client you send the update to.
 * @param syncedObjects Used to cache the already synced objects.
 */
void ApiListener::UpdateConfigObjectWithParents(const ConfigObject::Ptr& object, const Zone::Ptr& azone,
	const JsonRpcConnection::Ptr& client, std::unordered_set<ConfigObject*>& syncedObjects)
{
	if (syncedObjects.find(object.get()) != syncedObjects.end()) {
		return;
	}

	/* don't sync objects for non-matching parent-child zones */
	if (!azone->CanAccessObject(object)) {
		return;
	}
	syncedObjects.emplace(object.get());

	for (const auto& parent : DependencyGraph::GetParents(object)) {
		UpdateConfigObjectWithParents(parent, azone, client, syncedObjects);
	}

	/* send the config object to the connected client */
	UpdateConfigObject(object, nullptr, client);
}

void ApiListener::DeleteConfigObject(const ConfigObject::Ptr& object, const MessageOrigin::Ptr& origin,
	const JsonRpcConnection::Ptr& client)
{
	if (object->GetPackage() != "_api")
		return;

	auto typeName = object->GetReflectionType()->GetName();
	auto objName = object->GetName();

	/* Update the deletion timestamp only if the deletion didn't originate from another
	 * endpoint, because when this deletion was triggered via a JSON-RPC message, the
	 * stored timestamp is the one that was set in `ApiListener::ConfigDeleteObjectAPIHandler`
	 * and  already reflects the time the original deletion was triggered.
	 * Also set if no timestamp was stored yet, as a safeguard. There shouldn't be any
	 * situation where this happens, but that relies on the correct execution order of
	 * many other functions, like cascading deletes always propagating in the correct
	 * order through JSON-RPC, so the children are always deleted first.
	 */
	double deletionTime = GetRuntimeObjectDeletionTs(typeName, objName);
	if (!origin || origin->IsLocal() || deletionTime == 0) {
		deletionTime = Utility::GetTime();
		UpdateRuntimeObjectDeletionTs(typeName, objName, deletionTime);
	}

	/* only send objects to zones which have access to the object */
	if (client) {
		Zone::Ptr target_zone = client->GetEndpoint()->GetZone();

		if (target_zone && !target_zone->CanAccessObject(object)) {
			Log(LogDebug, "ApiListener")
				<< "Not sending 'delete config' message to unauthorized zone '" << target_zone->GetName() << "'"
				<< " for object: '" << object->GetName() << "'.";

			return;
		}
	}

	Dictionary::Ptr params = new Dictionary();

	Dictionary::Ptr message = new Dictionary({
		{ "jsonrpc", "2.0" },
		{ "method", "config::DeleteObject" },
		{ "params", params }
	});

	params->Set("name", object->GetName());
	params->Set("type", object->GetReflectionType()->GetName());
	params->Set("version", deletionTime);


#ifdef I2_DEBUG
	Log(LogDebug, "ApiListener")
		<< "Sent delete for object '" << object->GetName() << "': " << JsonEncode(params);
#endif /* I2_DEBUG */

	if (client)
		client->SendMessage(message);
	else {
		Zone::Ptr target = static_pointer_cast<Zone>(object->GetZone());

		if (!target)
			target = Zone::GetLocalZone();

		RelayMessage(origin, target, message, true);
	}
}

/* Initial sync on connect for new endpoints */
void ApiListener::SendRuntimeConfigObjects(const JsonRpcConnection::Ptr& aclient)
{
	Endpoint::Ptr endpoint = aclient->GetEndpoint();
	ASSERT(endpoint);

	Zone::Ptr azone = endpoint->GetZone();

	Log(LogInformation, "ApiListener")
		<< "Syncing runtime objects to endpoint '" << endpoint->GetName() << "'.";

	std::unordered_set<ConfigObject*> syncedObjects;
	for (const Type::Ptr& type : Type::GetAllTypes()) {
		if (auto *ctype = dynamic_cast<ConfigType *>(type.get())) {
			for (const auto& object : ctype->GetObjects()) {
				// All objects must be synced sorted by their dependency graph.
				// Otherwise, downtimes/comments etc. might get synced before their respective Checkables, which will
				// result in comments and downtimes being ignored by the other endpoint since it does not yet know
				// about their checkables. Given that the runtime config updates event does not trigger a reload on the
				// remote endpoint, these objects won't be synced again until the next reload.
				UpdateConfigObjectWithParents(object, azone, aclient, syncedObjects);
			}
		}
	}

	Log(LogInformation, "ApiListener")
		<< "Finished syncing runtime objects to endpoint '" << endpoint->GetName() << "'.";
}

/**
 * Prunes the list of deleted runtime objects.
 *
 * This takes into account the longest log duration of all the endpoints in the cluster and
 * then deletes the entries for objects that are older than that.
 *
 * The reasoning is that once a deletion is older than log duration of an endpoint it is
 * unlikely that we could still get any delayed updates to the object versions that were deleted.
 * At that point, either all endpoints are up-to-date, or the problematic messages have been
 * dropped from the replay log anyway.
 */
void ApiListener::PruneDeletedRuntimeObjects()
{
	auto deletedRuntimeObjects = GetDeletedRuntimeObjects();

	double maxLogDuration = 0;
	for (const auto &endpoint : ConfigType::GetObjectsByType<Endpoint>()) {
		maxLogDuration = std::max(maxLogDuration, endpoint->GetLogDuration());
	}
	double cutoff = Utility::GetTime() - maxLogDuration;

	ObjectLock lock(deletedRuntimeObjects);

	for (auto it = deletedRuntimeObjects->Begin(); it != deletedRuntimeObjects->End();) {
		if (it->second < cutoff) {
			deletedRuntimeObjects->Remove(it++);
		} else {
			++it;
		}
	}
}

static String MakeDeletionTimestampKey(const String& typeName, const String& objName)
{
	return typeName + ":" + objName;
}

/**
 * Get the timestamp at which the object has been most recently deleted.
 *
 * @param typeName The name of the tyope of the object
 * @param objName The name of the object
 * @return the timestamp of the object, or 0 if there was no entry.
 */
double ApiListener::GetRuntimeObjectDeletionTs(const String& typeName, const String& objName)
{
	auto dict = GetDeletedRuntimeObjects();
	auto ts = dict->Get(MakeDeletionTimestampKey(typeName, objName));
	if (ts.IsNumber()) {
		return ts.Get<double>();
	}
	return 0;
}

/**
 * Updates the deletion timestamp for the object.
 *
 * The timestamp will not be changed in case a newer timestamp has already been stored
 * for the object.
 *
 * @param typeName The name of the tyope of the object
 * @param objName The name of the object
 * @param ts the timestamp
 */
bool ApiListener::UpdateRuntimeObjectDeletionTs(const String& typeName, const String& objName, double ts)
{
	auto dict = GetDeletedRuntimeObjects();
	ObjectLock lock(dict);
	auto current = GetRuntimeObjectDeletionTs(typeName, objName);
	if (current > ts) {
		return false;
	}
	dict->Set(MakeDeletionTimestampKey(typeName, objName), ts);
	return true;
}

/**
 * Applies deletions that a previous process received after the current process has already loaded its config.
 */
void ApiListener::ApplyRestoredRuntimeObjectDeletions()
{
	ApiListener::Ptr listener = ApiListener::GetInstance();

	if (!listener) {
		return;
	}

	std::vector<std::pair<String, double>> deletions;

	{
		Dictionary::Ptr deleted = listener->GetDeletedRuntimeObjects();
		ObjectLock olock(deleted);

		for (const Dictionary::Pair& kv : deleted) {
			deletions.emplace_back(kv.first, kv.second);
		}
	}

	for (auto& [key, ts] : deletions) {
		auto pos = key.FindFirstOf(':');

		if (pos == String::NPos) {
			Log(LogCritical, "ApiListener") << "Key of runtime deletion entry '" << key << "' does not match the format.";
			continue;
		}

		String objTypeName = key.SubStr(0, pos);
		Type::Ptr ptype = Type::GetByName(objTypeName);
		auto* ctype = dynamic_cast<ConfigType*>(ptype.get());

		if (!ctype) {
			Log(LogCritical, "ApiListener") << "Config type '" << objTypeName << "' does not exist.";
			continue;
		}

		String objName = key.SubStr(pos + 1);
		ObjectNameLock objectNameLock(ptype, objName);
		ConfigObject::Ptr object = ctype->GetObject(objName);

		if (!object || object->GetPackage() != "_api" || object->GetVersion() > ts) {
			// These objects aren't relevant here or have been updated in the meantime.
			continue;
		}

		Log(LogWarning, "ApiListener")
			<< "Deleting object '" << objName << "' of type '" << ptype->GetName()
			<< "': it was deleted in the cluster during the last reload.";

		Array::Ptr errors = new Array();

		if (!ConfigObjectUtility::DeleteObject(object, true, errors, nullptr)) {
			ObjectLock olock(errors);
			for (auto& error : errors) {
				Log(LogCritical, "ApiListener", error);
			}
		}
	}
}
