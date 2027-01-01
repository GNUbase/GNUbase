// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"

#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

// Background jobs: long work such as backups, which runs on a thread of its own so that neither the command thread
// nor an audio thread waits for it. A command starts a job and returns at once; the job reports its progress with
// job.progress events and its outcome with job.finished, and job.cancel stops it.
namespace gnubase::engine
{
	class Engine;

	using JobId = uint64_t;

	// Thrown by JobContext::checkCancelled to end a cancelled job.
	class JobCancelled : public std::exception
	{
	public:
		const char* what() const noexcept override { return "cancelled"; }
	};

	// What a job's work gets while it runs on the job's thread.
	class JobContext
	{
	public:
		virtual ~JobContext() = default;
		JobContext() = default;
		JobContext(const JobContext&) = delete;
		JobContext& operator=(const JobContext&) = delete;

		virtual bool cancelled() const = 0;

		// Throws JobCancelled once job.cancel asked the job to stop.
		void checkCancelled() const
		{
			if (cancelled())
				throw JobCancelled();
		}

		// How far the work is, from 0 to 1, and what it is doing, e.g. the file it copies. Announced with a
		// job.progress event when it moved on by a percent or the detail changed.
		virtual void progress(double fraction, const std::string& detail) = 0;

		// Tells that the job waits before it goes on, such as a media library scan while the transport plays or
		// records, and what it waits for; false once it goes on. job.get and job.list say so meanwhile, and
		// job.progress announces the change.
		virtual void waiting(bool /*waiting*/, const std::string& /*detail*/) {}

		// Runs a command on the command thread, after the ones already waiting, and returns its result: how a job
		// changes the project. Its events reach every client before job.finished. Throws CommandError if it fails or
		// the engine stops first. It waits for the command even if the job is cancelled meanwhile.
		virtual Json command(std::string name, Json parameters) = 0;

		// Tells of a file that was missing before the job began and that the job goes on without, such as an audio file
		// that a render plays as silence: once the job is done, its result names them all in missingFiles.
		virtual void missingFile(const std::string& path) = 0;
	};

	// One of a job's count equal steps, by index: what it reports as its progress is the job's within that step.
	class StepProgress final : public JobContext
	{
	public:
		StepProgress(JobContext& job, size_t index, size_t count)
			: m_job(job), m_index(static_cast<double>(index)), m_count(static_cast<double>(count))
		{
		}
		bool cancelled() const override { return m_job.cancelled(); }
		void progress(double fraction, const std::string& detail) override
		{
			m_job.progress((m_index + fraction) / m_count, detail);
		}
		void waiting(bool waiting, const std::string& detail) override { m_job.waiting(waiting, detail); }
		Json command(std::string name, Json parameters) override
		{
			return m_job.command(std::move(name), std::move(parameters));
		}
		void missingFile(const std::string& path) override { m_job.missingFile(path); }

	private:
		JobContext& m_job;
		double m_index;
		double m_count;
	};

	// The engine's jobs. Each runs on a thread of its own at normal priority, never on an audio thread.
	class Jobs
	{
	public:
		explicit Jobs(Engine& engine);

		// Cancels the running jobs and waits for them.
		~Jobs();
		Jobs(const Jobs&) = delete;
		Jobs& operator=(const Jobs&) = delete;

		// Returns what the job ends with: its result in job.get and job.finished. A JobCancelled exception ends the
		// job as cancelled, any other exception as failed with the exception's message.
		using Work = std::function<Json(JobContext& context)>;

		// Starts work as a job of the given kind, e.g. "project.backup", announces it with job.started and returns
		// the job as job.get shows it. folder, if given, is where the job writes; see writesInto. subject, if given, is
		// what the job works on; see running. object, if given, is the id of the project object it works on, which
		// the job's JSON shows. file, if given, is the file the job writes; see writesFile. Only the command thread
		// starts jobs.
		Json start(std::string kind, Work work, const std::filesystem::path& folder = {}, const Json& subject = nullptr,
			const Json& object = nullptr, const std::filesystem::path& file = {});

		// Whether a running job writes into folder, a folder inside it or a folder around it.
		bool writesInto(const std::filesystem::path& folder) const;

		// Whether a running job writes file, whichever way it is spelled.
		bool writesFile(const std::filesystem::path& file) const;

		// Whether a job of the kind, e.g. "project.save", is running, or with besides, more than that many of them.
		bool runs(const std::string& kind, int besides = 0) const;

		// The running job of the kind that was started with that subject and isn't being cancelled, as job.get shows
		// it, so that a command can return it instead of starting another one; none without one.
		std::optional<Json> running(const std::string& kind, const Json& subject) const;

		// The JSON schema of a job as job.get shows it, for the results of commands that start one.
		static Json schema();
		bool cancelled(JobId job) const;

		// job.get, job.list and job.cancel.
		void registerCommands(Engine& engine);

		// Called on a job's thread after each job.progress it sends, outside every lock; see
		// Engine::setJobProgressHook.
		using ProgressHook = std::function<void(JobId job, const std::string& kind)>;
		void setProgressHook(ProgressHook hook);

	private:
		struct Job;
		class Context;

		static Json toJson(const Job& job);
		void finish(Job& job, const char* state, Json result, std::string error);

		Engine& m_engine;
		mutable std::mutex m_mutex; // guards the jobs and their states
		std::map<JobId, std::shared_ptr<Job>> m_jobs;
		JobId m_nextId = 1;
		ProgressHook m_progressHook; // for tests; empty for none
	};
}
