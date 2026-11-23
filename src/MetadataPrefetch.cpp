#include "MetadataPrefetch.h"

#include <gio/gio.h>

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

struct MetadataPrefetch::TaskState
{
	QuiverFile file;
	std::string uri;
	std::vector<DoneCallback> callbacks;
};

namespace
{

std::mutex g_inflightMutex;
std::map<std::string, std::weak_ptr<MetadataPrefetch::TaskState>> g_inflight;

void resolve_thread(GTask* task, gpointer, gpointer taskData, GCancellable*)
{
	auto* holder = static_cast<std::shared_ptr<MetadataPrefetch::TaskState>*>(taskData);
	const std::shared_ptr<MetadataPrefetch::TaskState> state = *holder;

	const std::string currentUri = state->file.GetURIString();
	if (currentUri.empty() || currentUri != state->uri)
	{
		g_task_return_boolean(task, TRUE);
		return;
	}

	if (!state->file.IsDateMetadataResolved())
	{
		state->file.ResolveDateTaken();
		state->file.GetTimeT();
	}

	g_task_return_boolean(task, TRUE);
}

void resolve_done(GObject*, GAsyncResult* result, gpointer)
{
	GTask* task = G_TASK(result);
	auto* holder = static_cast<std::shared_ptr<MetadataPrefetch::TaskState>*>(
		g_task_get_task_data(task));
	const std::shared_ptr<MetadataPrefetch::TaskState> state = *holder;

	{
		std::lock_guard<std::mutex> lock(g_inflightMutex);
		auto it = g_inflight.find(state->uri);
		if (g_inflight.end() != it && it->second.lock() == state)
			g_inflight.erase(it);
	}

	std::vector<MetadataPrefetch::DoneCallback> callbacks;
	callbacks.swap(state->callbacks);
	for (const MetadataPrefetch::DoneCallback& callback : callbacks)
	{
		if (callback)
			callback();
	}
}

}

void MetadataPrefetch::Request(const QuiverFile& file, DoneCallback onDone)
{
	const std::string key = file.GetURIString();
	if (key.empty() || file.IsFolder())
		return;

	if (file.IsDateMetadataResolved())
		return;

	std::shared_ptr<TaskState> state;
	{
		std::lock_guard<std::mutex> lock(g_inflightMutex);
		auto it = g_inflight.find(key);
		if (g_inflight.end() != it)
			state = it->second.lock();
		if (state)
		{
			if (onDone)
				state->callbacks.push_back(std::move(onDone));
			return;
		}

		state = std::make_shared<TaskState>();
		state->file = file;
		state->uri = key;
		if (onDone)
			state->callbacks.push_back(std::move(onDone));
		g_inflight[key] = state;
	}

	auto* holder = new std::shared_ptr<TaskState>(state);
	GTask* task = g_task_new(NULL, NULL, resolve_done, NULL);
	g_task_set_task_data(task, holder, [](gpointer data) {
		delete static_cast<std::shared_ptr<TaskState>*>(data);
	});
	g_task_run_in_thread(task, resolve_thread);
	g_object_unref(task);
}