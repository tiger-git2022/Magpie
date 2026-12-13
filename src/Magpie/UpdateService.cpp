#include "pch.h"
#include "UpdateService.h"
#include "App.h"
#include "AppSettings.h"
#include "ByteBuffer.h"
#include "CommonSharedConstants.h"
#include "JsonHelper.h"
#include "Logger.h"
#include "MainWindow.h"
#include "StrHelper.h"
#include "RapidJsonInsituMemStream.h"
#include "Version.h"
#include "Win32Helper.h"
#include <bcrypt.h>
#include <deque>
#include <memory>
#include <mutex>
#include <wil/resource.h>	// 再次包含以激活 CNG 相关包装器
#include <rapidjson/document.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Web.Http.h>
#include <winrt/Windows.Web.Http.Headers.h>
#include <zip/zip.h>

using namespace ::Magpie;
using namespace winrt::Magpie::implementation;
using namespace winrt;
using namespace Windows::Storage::Streams;
using namespace Windows::System::Threading;
using namespace Windows::Web::Http;

namespace Magpie {

static constexpr Version MAGPIE_VERSION(MP_MAJOR_VERSION, MP_MINOR_VERSION, MP_PATCH_VERSION);

static constexpr uint32_t MD5_HASH_LENGTH = 16;

static constexpr std::wstring_view FORK_UPDATE_PROXY_ORIGIN = L"https://gh.19890704.xyz";
static constexpr std::wstring_view FORK_UPDATE_PROXY_GITHUB_PREFIX = L"https://gh.19890704.xyz/github/";
static constexpr std::wstring_view FORK_UPDATE_REPO = L"tiger-git2022/Magpie";
static constexpr std::wstring_view GITHUB_URL_PREFIX = L"https://github.com/";

static constexpr std::chrono::seconds SLOW_PROXY_WARMUP{ 8 };
static constexpr std::chrono::seconds SLOW_PROXY_WINDOW{ 5 };
static constexpr uint64_t SLOW_PROXY_MIN_BYTES_PER_SEC = 200 * 1024;
static constexpr uint64_t SLOW_PROXY_MIN_WINDOW_BYTES = SLOW_PROXY_MIN_BYTES_PER_SEC * 5;
static constexpr std::chrono::seconds DIRECT_FALLBACK_TIMEOUT{ 10 };
static constexpr std::chrono::milliseconds WATCHDOG_CHECK_INTERVAL{ 500 };

void UpdateService::Initialize() noexcept {
	// 只有发布版本能检查更新
#ifdef MP_VERSION_STRING
	AppSettings& settings = AppSettings::Get();
	if (settings.IsAutoCheckForUpdates()) {
		_StartTimer();
		// 启动时检查一次
		_Timer_Tick(nullptr);
	}

	_autoCheckForUpdatesChangedRevoker = settings.IsAutoCheckForUpdatesChanged(
		auto_revoke, std::bind_front(&UpdateService::_AppSettings_IsAutoCheckForUpdatesChanged, this));

	_mainWindowDestroyedRevoker = App::Get().MainWindow().Destroyed(
		auto_revoke, std::bind_front(&UpdateService::_MainWindow_Destroyed, this));
#endif
}

void UpdateService::Uninitialize() noexcept {
	_mainWindowDestroyedRevoker.Revoke();
	_autoCheckForUpdatesChangedRevoker.Revoke();
}

fire_and_forget UpdateService::CheckForUpdatesAsync(bool isAutoUpdate) {
	if (_status == UpdateStatus::Checking) {
		co_return;
	}

	_Status(UpdateStatus::Checking);

	// 由于使用原位解析，缓冲区必须在 rapidjson::Document 使用完毕后释放
	IBuffer buffer{ nullptr };
	bool usedProxy = false;
	{
		HttpClient httpClient;
		const std::wstring proxyUrl = StrHelper::Concat(
			FORK_UPDATE_PROXY_ORIGIN, L"/github/", FORK_UPDATE_REPO,
			L"/releases/latest/download/version.json"
		);
		const std::wstring directUrl = StrHelper::Concat(
			GITHUB_URL_PREFIX, FORK_UPDATE_REPO,
			L"/releases/latest/download/version.json"
		);

		try {
			buffer = co_await httpClient.GetBufferAsync(Uri(proxyUrl));
			usedProxy = true;
		} catch (const hresult_error& e) {
			Logger::Get().ComWarn(
				StrHelper::Concat("通过代理域名检查更新失败，尝试直连 GitHub: ", StrHelper::UTF16ToUTF8(e.message())),
				e.code()
			);
		}

		if (!buffer) {
			try {
				buffer = co_await httpClient.GetBufferAsync(Uri(directUrl));
			} catch (const hresult_error& e) {
				Logger::Get().ComError(
					StrHelper::Concat("检查更新失败: ", StrHelper::UTF16ToUTF8(e.message())),
					e.code()
				);

				if (e.code() == HTTP_E_STATUS_NOT_FOUND) {
					// 404 表示没有更新可用
					_Status(UpdateStatus::NoUpdate);
				} else {
					_Status(UpdateStatus::ErrorWhileChecking);
				}

				co_return;
			}
		}
	}

	rapidjson::Document doc;
	{
		RapidJsonInsituMemStream memStream((char*)buffer.data(), buffer.Length());
		doc.ParseStream<rapidjson::kParseInsituFlag>(memStream);
	}

	if (doc.HasParseError()) {
		Logger::Get().Error(fmt::format("解析 json 失败\n\t错误码: {}", (int)doc.GetParseError()));
		_Status(UpdateStatus::ErrorWhileChecking);
		co_return;
	}
	
	if (!doc.IsObject()) {
		Logger::Get().Error("根元素不是对象");
		_Status(UpdateStatus::ErrorWhileChecking);
		co_return;
	}

	auto rootObj = const_cast<const rapidjson::Document&>(doc).GetObj();

	wil::zstring_view versionStr;
	if (!JsonHelper::ReadString(rootObj, "version", versionStr, true)) {
		Logger::Get().Error("解析 version 失败");
		_Status(UpdateStatus::ErrorWhileChecking);
		co_return;
	}

	Version remoteVersion;
	if(!remoteVersion.Parse(versionStr)) {
		Logger::Get().Error("解析版本号失败");
		_Status(UpdateStatus::ErrorWhileChecking);
		co_return;
	}

	if (remoteVersion <= MAGPIE_VERSION) {
		_Status(UpdateStatus::NoUpdate);
		co_return;
	}

	if (!JsonHelper::ReadString(rootObj, "tag", _tag, true) || _tag.empty()) {
		Logger::Get().Error("解析 tag 失败");
		_Status(UpdateStatus::ErrorWhileChecking);
		co_return;
	}

	auto it = rootObj.FindMember("binary");
	if (it == rootObj.end()) {
		Logger::Get().Error("找不到 binary 成员");
		_Status(UpdateStatus::ErrorWhileChecking);
		co_return;
	}
	if (!it->value.IsObject()) {
		Logger::Get().Error("binary 成员不是对象");
		_Status(UpdateStatus::ErrorWhileChecking);
		co_return;
	}
	auto binaryObj = it->value.GetObj();
	const char* platform =
#ifdef _M_X64
	"x64";
#elif defined(_M_ARM64)
	"ARM64";
#else
	static_assert(false, "不支持的架构")
#endif
	it = binaryObj.FindMember(platform);
	if (it == binaryObj.end()) {
		Logger::Get().Error(StrHelper::Concat("找不到 ", platform, "成员"));
		// 还不支持此架构
		_Status(UpdateStatus::NoUpdate);
		co_return;
	}
	if (!it->value.IsObject()) {
		Logger::Get().Error(StrHelper::Concat(platform, " 成员不是对象"));
		_Status(UpdateStatus::ErrorWhileChecking);
		co_return;
	}
	auto platformObj = it->value.GetObj();

	if (!JsonHelper::ReadString(platformObj, "url", _binaryUrl, true) || _binaryUrl.empty()) {
		Logger::Get().Error("解析 url 失败");
		_Status(UpdateStatus::ErrorWhileChecking);
		co_return;
	}

	if (usedProxy && _binaryUrl.starts_with(GITHUB_URL_PREFIX)) {
		_binaryUrl = StrHelper::Concat(
			FORK_UPDATE_PROXY_ORIGIN, L"/github/",
			std::wstring_view(_binaryUrl).substr(GITHUB_URL_PREFIX.size())
		);
	}

	if (!JsonHelper::ReadString(platformObj, "hash", _binaryHash, true) || _binaryHash.empty()) {
		Logger::Get().Error("解析 hash 失败");
		_Status(UpdateStatus::ErrorWhileChecking);
		co_return;
	}

	_Status(UpdateStatus::Available);
	if (isAutoUpdate) {
		IsShowOnHomePage(true);
	}
}

static std::wstring Md5ToHex(const uint8_t* data) {
	static wchar_t oct2Hex[16] = {
		L'0',L'1',L'2',L'3',L'4',L'5',L'6',L'7',
		L'8',L'9',L'a',L'b',L'c',L'd',L'e',L'f'
	};

	std::wstring result(32, 0);
	wchar_t* pResult = &result[0];

	for (uint32_t i = 0; i < MD5_HASH_LENGTH; ++i) {
		uint8_t b = data[i];
		*pResult++ = oct2Hex[(b >> 4) & 0xf];
		*pResult++ = oct2Hex[b & 0xf];
	}

	return result;
}

namespace {

enum class DownloadAttemptOutcome {
	Succeeded,
	Cancelled,
	ProxySlow,
	RangeNotSatisfiable,
	Failed
};

struct DownloadSpeedMonitor {
	using Clock = std::chrono::steady_clock;

	Clock::time_point startedAt = Clock::now();
	std::deque<std::pair<Clock::time_point, uint64_t>> samples;
	uint64_t windowBytes = 0;

	void Prune(Clock::time_point now) noexcept {
		while (!samples.empty() && (now - samples.front().first) > SLOW_PROXY_WINDOW) {
			windowBytes -= samples.front().second;
			samples.pop_front();
		}
	}

	void Record(uint64_t bytes, Clock::time_point now) {
		if (bytes > 0) {
			samples.emplace_back(now, bytes);
			windowBytes += bytes;
		}
		Prune(now);
	}

	bool IsSlow(Clock::time_point now) noexcept {
		Prune(now);
		if ((now - startedAt) < SLOW_PROXY_WARMUP) {
			return false;
		}
		return windowBytes < SLOW_PROXY_MIN_WINDOW_BYTES;
	}

	uint64_t SpeedBytesPerSec(Clock::time_point now) noexcept {
		Prune(now);
		return windowBytes / 5;
	}
};

struct DownloadAttemptWatchdog {
	std::mutex mutex;
	IAsyncInfo activeOp{ nullptr };
	ThreadPoolTimer timer{ nullptr };
	bool monitorSlow = false;
	std::chrono::milliseconds stallTimeout{ 0 };
	std::chrono::steady_clock::time_point lastActivity = std::chrono::steady_clock::now();
	DownloadSpeedMonitor speedMonitor;
	bool userCancelled = false;
	bool slowTriggered = false;
	bool timedOut = false;
	uint64_t slowSpeedBytesPerSec = 0;

	void StartTimer(const std::shared_ptr<DownloadAttemptWatchdog>& self) {
		if (!monitorSlow && stallTimeout.count() <= 0) {
			return;
		}

		std::weak_ptr<DownloadAttemptWatchdog> weakSelf = self;
		ThreadPoolTimer createdTimer = ThreadPoolTimer::CreatePeriodicTimer(
			[weakSelf](const ThreadPoolTimer&) {
				if (std::shared_ptr<DownloadAttemptWatchdog> locked = weakSelf.lock()) {
					locked->OnTimerTick();
				}
			},
			WATCHDOG_CHECK_INTERVAL
		);

		std::scoped_lock lock(mutex);
		timer = std::move(createdTimer);
	}

	void Stop() noexcept {
		ThreadPoolTimer timerToCancel{ nullptr };
		{
			std::scoped_lock lock(mutex);
			activeOp = nullptr;
			timerToCancel = std::move(timer);
		}

		if (timerToCancel) {
			try {
				timerToCancel.Cancel();
			} catch (...) {
				// 忽略取消计时器时的异常
			}
		}
	}

	void SetActiveOp(const IAsyncInfo& op) noexcept {
		bool shouldCancel = false;
		{
			std::scoped_lock lock(mutex);
			if (userCancelled || slowTriggered || timedOut) {
				shouldCancel = true;
			} else {
				activeOp = op;
			}
		}

		if (shouldCancel && op) {
			try {
				op.Cancel();
			} catch (...) {
			}
		}
	}

	void ClearActiveOp() noexcept {
		std::scoped_lock lock(mutex);
		activeOp = nullptr;
	}

	void NotifyActivity(uint64_t bytes) {
		IAsyncInfo opToCancel{ nullptr };
		{
			std::scoped_lock lock(mutex);
			const auto now = std::chrono::steady_clock::now();
			lastActivity = now;
			if (monitorSlow) {
				speedMonitor.Record(bytes, now);
				if (!userCancelled && !slowTriggered && speedMonitor.IsSlow(now)) {
					slowTriggered = true;
					slowSpeedBytesPerSec = speedMonitor.SpeedBytesPerSec(now);
					opToCancel = activeOp;
				}
			}
		}

		if (opToCancel) {
			try {
				opToCancel.Cancel();
			} catch (...) {
			}
		}
	}

	void CancelByUser() noexcept {
		IAsyncInfo opToCancel{ nullptr };
		{
			std::scoped_lock lock(mutex);
			userCancelled = true;
			opToCancel = activeOp;
		}

		if (opToCancel) {
			try {
				opToCancel.Cancel();
			} catch (...) {
			}
		}
	}

	void OnTimerTick() noexcept {
		IAsyncInfo opToCancel{ nullptr };
		{
			std::scoped_lock lock(mutex);
			if (userCancelled || slowTriggered || timedOut) {
				return;
			}

			const auto now = std::chrono::steady_clock::now();
			if (stallTimeout.count() > 0 && (now - lastActivity) >= stallTimeout) {
				timedOut = true;
				opToCancel = activeOp;
			} else if (monitorSlow && speedMonitor.IsSlow(now)) {
				slowTriggered = true;
				slowSpeedBytesPerSec = speedMonitor.SpeedBytesPerSec(now);
				opToCancel = activeOp;
			}
		}

		if (opToCancel) {
			try {
				opToCancel.Cancel();
			} catch (...) {
			}
		}
	}

	bool IsUserCancelled() noexcept {
		std::scoped_lock lock(mutex);
		return userCancelled;
	}

	bool IsSlowTriggered() noexcept {
		std::scoped_lock lock(mutex);
		return slowTriggered;
	}

	bool IsTimedOut() noexcept {
		std::scoped_lock lock(mutex);
		return timedOut;
	}

	uint64_t SlowSpeedBytesPerSec() noexcept {
		std::scoped_lock lock(mutex);
		return slowSpeedBytesPerSec;
	}
};

std::mutex s_activeWatchdogMutex;
std::weak_ptr<DownloadAttemptWatchdog> s_activeWatchdog;

uint64_t GetFileSizeBytes(const std::wstring& path) noexcept {
	WIN32_FILE_ATTRIBUTE_DATA data{};
	if (!GetFileAttributesEx(path.c_str(), GetFileExInfoStandard, &data)) {
		return 0;
	}

	ULARGE_INTEGER size{};
	size.HighPart = data.nFileSizeHigh;
	size.LowPart = data.nFileSizeLow;
	return size.QuadPart;
}

bool VerifyFileMd5(const std::wstring& filePath, std::wstring_view expectedHex) noexcept {
	wil::unique_hfile file(CreateFile2(
		filePath.c_str(), GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, nullptr));
	if (!file) {
		Logger::Get().Win32Error("打开 update.zip 校验哈希失败");
		return false;
	}

	wil::unique_bcrypt_algorithm hAlg;
	NTSTATUS status = BCryptOpenAlgorithmProvider(hAlg.put(), BCRYPT_MD5_ALGORITHM, nullptr, 0);
	if (status != STATUS_SUCCESS) {
		Logger::Get().NTError("BCryptOpenAlgorithmProvider 失败", status);
		return false;
	}

	ULONG result = 0;

#ifdef _DEBUG
	{
		uint32_t hashLen = 0;
		std::ignore = BCryptGetProperty(hAlg.get(), BCRYPT_HASH_LENGTH,
			(PUCHAR)&hashLen, sizeof(hashLen), &result, 0);
		assert(hashLen == MD5_HASH_LENGTH);
	}
#endif

	uint32_t hashObjSize = 0;
	status = BCryptGetProperty(hAlg.get(), BCRYPT_OBJECT_LENGTH,
		(PUCHAR)&hashObjSize, sizeof(hashObjSize), &result, 0);
	if (status != STATUS_SUCCESS) {
		Logger::Get().NTError("BCryptGetProperty 失败", status);
		return false;
	}

	ByteBuffer hashObj(hashObjSize, for_overwrite);

	wil::unique_bcrypt_hash hHash;
	status = BCryptCreateHash(
		hAlg.get(), hHash.put(), hashObj.Data(), hashObjSize, NULL, 0, 0);
	if (status != STATUS_SUCCESS) {
		Logger::Get().NTError("BCryptCreateHash 失败", status);
		return false;
	}

	static constexpr DWORD READ_BUFFER_SIZE = 64 * 1024;
	ByteBuffer readBuffer(READ_BUFFER_SIZE, for_overwrite);
	while (true) {
		DWORD bytesRead = 0;
		if (!ReadFile(file.get(), readBuffer.Data(), READ_BUFFER_SIZE, &bytesRead, nullptr)) {
			Logger::Get().Win32Error("ReadFile 校验 update.zip 失败");
			return false;
		}
		if (bytesRead == 0) {
			break;
		}

		status = BCryptHashData(hHash.get(), readBuffer.Data(), bytesRead, 0);
		if (status != STATUS_SUCCESS) {
			Logger::Get().NTError("BCryptHashData 失败", status);
			return false;
		}
	}

	std::array<uint8_t, MD5_HASH_LENGTH> hash{};
	status = BCryptFinishHash(hHash.get(), hash.data(), static_cast<ULONG>(hash.size()), 0);
	if (status != STATUS_SUCCESS) {
		Logger::Get().NTError("BCryptFinishHash 失败", status);
		return false;
	}

	if (Md5ToHex(hash.data()) != expectedHex) {
		Logger::Get().Error("下载失败: 哈希不匹配");
		return false;
	}

	return true;
}

IAsyncAction DownloadAttemptAsync(
	std::wstring url,
	std::wstring targetPath,
	bool resume,
	bool monitorSlow,
	std::chrono::milliseconds stallTimeout,
	std::shared_ptr<DownloadAttemptOutcome> outcomeOut,
	std::function<void(double)> onProgress
) {
	*outcomeOut = DownloadAttemptOutcome::Failed;

	auto watchdog = std::make_shared<DownloadAttemptWatchdog>();
	watchdog->monitorSlow = monitorSlow;
	watchdog->stallTimeout = stallTimeout;

	{
		std::scoped_lock lock(s_activeWatchdogMutex);
		s_activeWatchdog = watchdog;
	}
	auto cleanupWatchdog = wil::scope_exit([watchdog]() noexcept {
		watchdog->Stop();
		std::scoped_lock lock(s_activeWatchdogMutex);
		if (s_activeWatchdog.lock() == watchdog) {
			s_activeWatchdog.reset();
		}
	});

	watchdog->StartTimer(watchdog);

	try {
		const uint64_t savedBytes = resume ? GetFileSizeBytes(targetPath) : 0;

		HttpClient httpClient;
		HttpRequestMessage request(HttpMethod::Get(), Uri(url));
		if (savedBytes > 0) {
			std::ignore = request.Headers().TryAppendWithoutValidation(
				L"Range",
				StrHelper::Concat(L"bytes=", StrHelper::ToWString(savedBytes), L"-")
			);
		}

		auto sendOp = httpClient.SendRequestAsync(request, HttpCompletionOption::ResponseHeadersRead);
		watchdog->SetActiveOp(sendOp.as<IAsyncInfo>());
		HttpResponseMessage response = co_await sendOp;
		watchdog->ClearActiveOp();

		if (watchdog->IsUserCancelled()) {
			*outcomeOut = DownloadAttemptOutcome::Cancelled;
			co_return;
		}
		if (watchdog->IsSlowTriggered()) {
			Logger::Get().Warn(fmt::format(
				"代理下载持续低速（约 {} KB/s），切换直连 GitHub",
				watchdog->SlowSpeedBytesPerSec() / 1024
			));
			*outcomeOut = DownloadAttemptOutcome::ProxySlow;
			co_return;
		}
		if (watchdog->IsTimedOut()) {
			Logger::Get().Warn("下载响应超时");
			*outcomeOut = DownloadAttemptOutcome::Failed;
			co_return;
		}

		watchdog->NotifyActivity(0);

		const HttpStatusCode statusCode = response.StatusCode();
		if (savedBytes > 0 && statusCode == HttpStatusCode::RequestedRangeNotSatisfiable) {
			Logger::Get().Warn("断点续传返回 HTTP 416，将重新下载");
			*outcomeOut = DownloadAttemptOutcome::RangeNotSatisfiable;
			co_return;
		}

		if (!response.IsSuccessStatusCode()) {
			Logger::Get().Warn(fmt::format("下载请求失败，HTTP 状态码: {}", static_cast<int32_t>(statusCode)));
			*outcomeOut = DownloadAttemptOutcome::Failed;
			co_return;
		}

		IHttpContent content = response.Content();
		if (!content) {
			Logger::Get().Warn("下载响应体为空");
			*outcomeOut = DownloadAttemptOutcome::Failed;
			co_return;
		}

		uint64_t contentLength = 0;
		bool hasContentLength = false;
		if (std::optional<uint64_t> lenRef = content.Headers().ContentLength()) {
			contentLength = *lenRef;
			hasContentLength = true;
		}

		bool append = false;
		uint64_t bytesReceived = 0;
		uint64_t totalBytes = 0;

		if (savedBytes > 0 && statusCode == HttpStatusCode::PartialContent) {
			if (Windows::Web::Http::Headers::HttpContentRangeHeaderValue contentRange = content.Headers().ContentRange()) {
				std::optional<uint64_t> firstByte = contentRange.FirstBytePosition();
				if (!firstByte || *firstByte != savedBytes) {
					Logger::Get().Warn("服务器返回的 Content-Range 起始偏移与本地断点不匹配");
					*outcomeOut = DownloadAttemptOutcome::Failed;
					co_return;
				}
				if (std::optional<uint64_t> totalLen = contentRange.Length()) {
					totalBytes = *totalLen;
				}
			}

			if (totalBytes == 0 && hasContentLength) {
				totalBytes = savedBytes + contentLength;
			}
			append = true;
			bytesReceived = savedBytes;
		} else {
			append = false;
			bytesReceived = 0;
			if (hasContentLength) {
				totalBytes = contentLength;
			}
		}

		auto streamOp = content.ReadAsInputStreamAsync();
		watchdog->SetActiveOp(streamOp.as<IAsyncInfo>());
		IInputStream httpStream = co_await streamOp;
		watchdog->ClearActiveOp();

		auto closeStream = wil::scope_exit([httpStream]() noexcept {
			try {
				httpStream.Close();
			} catch (...) {
			}
		});

		if (watchdog->IsUserCancelled()) {
			*outcomeOut = DownloadAttemptOutcome::Cancelled;
			co_return;
		}
		if (watchdog->IsSlowTriggered()) {
			Logger::Get().Warn(fmt::format(
				"代理下载持续低速（约 {} KB/s），切换直连 GitHub",
				watchdog->SlowSpeedBytesPerSec() / 1024
			));
			*outcomeOut = DownloadAttemptOutcome::ProxySlow;
			co_return;
		}

		wil::unique_hfile updatePkg;
		auto ensureFileOpen = [&]() -> bool {
			if (updatePkg) {
				return true;
			}
			updatePkg.reset(CreateFile2(
				targetPath.c_str(),
				GENERIC_WRITE,
				0,
				append ? OPEN_ALWAYS : CREATE_ALWAYS,
				nullptr
			));
			if (!updatePkg) {
				Logger::Get().Win32Error("打开 update.zip 失败");
				return false;
			}
			if (append) {
				LARGE_INTEGER zero{};
				if (!SetFilePointerEx(updatePkg.get(), zero, nullptr, FILE_END)) {
					Logger::Get().Win32Error("SetFilePointerEx 失败");
					updatePkg.reset();
					return false;
				}
			}
			return true;
		};

		Buffer buffer(64 * 1024);
		while (true) {
			auto readOp = httpStream.ReadAsync(buffer, buffer.Capacity(), InputStreamOptions::Partial);
			watchdog->SetActiveOp(readOp.as<IAsyncInfo>());
			IBuffer resultBuffer = co_await readOp;
			watchdog->ClearActiveOp();

			if (watchdog->IsUserCancelled()) {
				*outcomeOut = DownloadAttemptOutcome::Cancelled;
				co_return;
			}

			const uint32_t bufferSize = resultBuffer.Length();
			if (bufferSize == 0) {
				if (watchdog->IsSlowTriggered()) {
					Logger::Get().Warn(fmt::format(
						"代理下载持续低速（约 {} KB/s），切换直连 GitHub",
						watchdog->SlowSpeedBytesPerSec() / 1024
					));
					*outcomeOut = DownloadAttemptOutcome::ProxySlow;
					co_return;
				}
				if (watchdog->IsTimedOut()) {
					Logger::Get().Warn("下载读取超时");
					*outcomeOut = DownloadAttemptOutcome::Failed;
					co_return;
				}
				break;
			}

			if (!ensureFileOpen()) {
				*outcomeOut = DownloadAttemptOutcome::Failed;
				co_return;
			}

			const uint8_t* bufferData = resultBuffer.data();
			if (!Win32Helper::WriteFile(updatePkg.get(), std::span(bufferData, bufferSize))) {
				Logger::Get().Error("Win32Helper::WriteFile 失败");
				*outcomeOut = DownloadAttemptOutcome::Failed;
				co_return;
			}

			bytesReceived += bufferSize;
			if (totalBytes > 0 && onProgress) {
				onProgress(std::min(1.0, static_cast<double>(bytesReceived) / static_cast<double>(totalBytes)));
			}

			watchdog->NotifyActivity(bufferSize);
			if (watchdog->IsSlowTriggered()) {
				Logger::Get().Warn(fmt::format(
					"代理下载持续低速（约 {} KB/s），切换直连 GitHub",
					watchdog->SlowSpeedBytesPerSec() / 1024
				));
				*outcomeOut = DownloadAttemptOutcome::ProxySlow;
				co_return;
			}
		}

		if (!updatePkg && !append) {
			if (!ensureFileOpen()) {
				*outcomeOut = DownloadAttemptOutcome::Failed;
				co_return;
			}
		}

		if (totalBytes > 0 && bytesReceived != totalBytes) {
			Logger::Get().Warn(fmt::format("下载不完整: {} / {} 字节", bytesReceived, totalBytes));
			*outcomeOut = DownloadAttemptOutcome::Failed;
			co_return;
		}

		*outcomeOut = DownloadAttemptOutcome::Succeeded;
	} catch (const hresult_error& e) {
		watchdog->ClearActiveOp();
		if (watchdog->IsUserCancelled()) {
			*outcomeOut = DownloadAttemptOutcome::Cancelled;
		} else if (watchdog->IsSlowTriggered()) {
			Logger::Get().Warn(fmt::format(
				"代理下载持续低速（约 {} KB/s），切换直连 GitHub",
				watchdog->SlowSpeedBytesPerSec() / 1024
			));
			*outcomeOut = DownloadAttemptOutcome::ProxySlow;
		} else if (watchdog->IsTimedOut()) {
			Logger::Get().Warn("下载连接或传输超时");
			*outcomeOut = DownloadAttemptOutcome::Failed;
		} else {
			Logger::Get().ComWarn(
				StrHelper::Concat("下载请求异常: ", StrHelper::UTF16ToUTF8(e.message())),
				e.code()
			);
			*outcomeOut = DownloadAttemptOutcome::Failed;
		}
	}
}

} // namespace

fire_and_forget UpdateService::DownloadAndInstall() {
	assert(_status == UpdateStatus::Available || _status == UpdateStatus::ErrorWhileDownloading);
	_Status(UpdateStatus::Downloading);

	_downloadProgress = 0;
	_downloadCancelled = false;
	DownloadProgressChanged.Invoke(_downloadProgress);

	// 清空 update 文件夹
	if (Win32Helper::DirExists(CommonSharedConstants::UPDATE_DIR)) {
		// 清空失败也继续
		HRESULT hr = wil::RemoveDirectoryRecursiveNoThrow(
			CommonSharedConstants::UPDATE_DIR, wil::RemoveDirectoryOptions::KeepRootDirectory);
		if (FAILED(hr)) {
			Logger::Get().ComError("RemoveDirectoryRecursiveNoThrow 失败", hr);
		}
	} else {
		if (!Win32Helper::CreateDir(CommonSharedConstants::UPDATE_DIR)) {
			Logger::Get().Error("创建 update 文件夹失败");
			_Status(UpdateStatus::ErrorWhileDownloading);
			co_return;
		}
	}

	std::wstring updatePkgPath = StrHelper::Concat(CommonSharedConstants::UPDATE_DIR, L"\\update.zip");
	DeleteFile(updatePkgPath.c_str());

	auto onProgress = [this](double progress) {
		_downloadProgress = progress;
		DownloadProgressChanged.Invoke(_downloadProgress);
	};

	const bool isProxyUrl = _binaryUrl.starts_with(FORK_UPDATE_PROXY_GITHUB_PREFIX);
	std::wstring directUrl;
	if (isProxyUrl) {
		directUrl = StrHelper::Concat(
			GITHUB_URL_PREFIX,
			std::wstring_view(_binaryUrl).substr(FORK_UPDATE_PROXY_GITHUB_PREFIX.size())
		);
	}

	auto outcome = std::make_shared<DownloadAttemptOutcome>(DownloadAttemptOutcome::Failed);
	bool downloadSucceeded = false;

	if (!isProxyUrl) {
		co_await DownloadAttemptAsync(
			_binaryUrl, updatePkgPath, false, false, std::chrono::milliseconds(0), outcome, onProgress);
		if (_downloadCancelled || *outcome == DownloadAttemptOutcome::Cancelled) {
			DeleteFile(updatePkgPath.c_str());
			_Status(UpdateStatus::Available);
			co_return;
		}
		downloadSucceeded = (*outcome == DownloadAttemptOutcome::Succeeded) && VerifyFileMd5(updatePkgPath, _binaryHash);
	} else {
		co_await DownloadAttemptAsync(
			_binaryUrl, updatePkgPath, false, true, std::chrono::milliseconds(0), outcome, onProgress);
		if (_downloadCancelled || *outcome == DownloadAttemptOutcome::Cancelled) {
			DeleteFile(updatePkgPath.c_str());
			_Status(UpdateStatus::Available);
			co_return;
		}

		if (*outcome == DownloadAttemptOutcome::Succeeded) {
			if (VerifyFileMd5(updatePkgPath, _binaryHash)) {
				downloadSucceeded = true;
			} else {
				DeleteFile(updatePkgPath.c_str());
				*outcome = DownloadAttemptOutcome::Failed;
			}
		}

		if (!downloadSucceeded) {
			if (*outcome == DownloadAttemptOutcome::ProxySlow) {
				co_await DownloadAttemptAsync(
					directUrl, updatePkgPath, true, false, DIRECT_FALLBACK_TIMEOUT, outcome, onProgress);
				if (_downloadCancelled || *outcome == DownloadAttemptOutcome::Cancelled) {
					DeleteFile(updatePkgPath.c_str());
					_Status(UpdateStatus::Available);
					co_return;
				}

				if (*outcome == DownloadAttemptOutcome::Succeeded && VerifyFileMd5(updatePkgPath, _binaryHash)) {
					downloadSucceeded = true;
				} else {
					if (*outcome == DownloadAttemptOutcome::RangeNotSatisfiable ||
						*outcome == DownloadAttemptOutcome::Succeeded) {
						DeleteFile(updatePkgPath.c_str());
					}

					Logger::Get().Warn("直连 GitHub 回退失败，恢复使用代理不限速继续下载");
					co_await DownloadAttemptAsync(
						_binaryUrl, updatePkgPath, true, false, std::chrono::milliseconds(0), outcome, onProgress);
					if (_downloadCancelled || *outcome == DownloadAttemptOutcome::Cancelled) {
						DeleteFile(updatePkgPath.c_str());
						_Status(UpdateStatus::Available);
						co_return;
					}

					if (*outcome == DownloadAttemptOutcome::RangeNotSatisfiable) {
						DeleteFile(updatePkgPath.c_str());
						co_await DownloadAttemptAsync(
							_binaryUrl, updatePkgPath, false, false, std::chrono::milliseconds(0), outcome, onProgress);
						if (_downloadCancelled || *outcome == DownloadAttemptOutcome::Cancelled) {
							DeleteFile(updatePkgPath.c_str());
							_Status(UpdateStatus::Available);
							co_return;
						}
					}

					downloadSucceeded = (*outcome == DownloadAttemptOutcome::Succeeded) &&
						VerifyFileMd5(updatePkgPath, _binaryHash);
				}
			} else {
				DeleteFile(updatePkgPath.c_str());
				Logger::Get().Warn("代理下载失败，尝试直连 GitHub 下载");
				co_await DownloadAttemptAsync(
					directUrl, updatePkgPath, false, false, std::chrono::milliseconds(0), outcome, onProgress);
				if (_downloadCancelled || *outcome == DownloadAttemptOutcome::Cancelled) {
					DeleteFile(updatePkgPath.c_str());
					_Status(UpdateStatus::Available);
					co_return;
				}

				downloadSucceeded = (*outcome == DownloadAttemptOutcome::Succeeded) &&
					VerifyFileMd5(updatePkgPath, _binaryHash);
			}
		}
	}

	if (!downloadSucceeded) {
		DeleteFile(updatePkgPath.c_str());
		Logger::Get().Error("下载更新失败");
		_Status(UpdateStatus::ErrorWhileDownloading);
		co_return;
	}

	// 后台解压 zip
	co_await resume_background();

	// kuba-zip 内部使用 UTF-8 编码
	int ec = zip_extract(
		StrHelper::UTF16ToUTF8(updatePkgPath).c_str(),
		StrHelper::UTF16ToUTF8(CommonSharedConstants::UPDATE_DIR).c_str(),
		nullptr,
		nullptr
	);
	if (ec < 0) {
		Logger::Get().Error(fmt::format("解压失败，错误代码: {}", ec));
		co_await App::Get().Dispatcher();
		_Status(UpdateStatus::ErrorWhileDownloading);
		co_return;
	}

	DeleteFile(updatePkgPath.c_str());

	std::wstring magpieExePath = StrHelper::Concat(CommonSharedConstants::UPDATE_DIR, L"\\Magpie.exe");
	std::wstring updaterExePath = StrHelper::Concat(CommonSharedConstants::UPDATE_DIR, L"\\Updater.exe");
	if (!Win32Helper::FileExists(magpieExePath.c_str()) || !Win32Helper::FileExists(updaterExePath.c_str())) {
		Logger::Get().Error("未找到 Magpie.exe 或 Updater.exe");
		co_await App::Get().Dispatcher();
		_Status(UpdateStatus::ErrorWhileDownloading);
		co_return;
	}

	co_await App::Get().Dispatcher();

	if (_downloadCancelled) {
		Logger::Get().Info("下载已取消");
		_Status(UpdateStatus::Available);
		co_return;
	}

	_Status(UpdateStatus::Installing);

	// 安装更新流程
	// ----------------------------------------------------
	// Magpie.exe
	// 1. 下载并解压新版本至 update 文件夹
	// 2. 将 Updater.exe 复制到根目录
	// 3. 运行 Updater.exe 然后退出
	// 
	// Updater.exe
	// 1. 等待 Magpie.exe 退出
	// 2. 删除旧版本文件，复制新版本文件，删除 update 文件夹
	// 3. 启动 Magpie.exe 然后退出

	MoveFileEx(updaterExePath.c_str(), L"Updater.exe", MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);

	std::wstring workingDir;
	HRESULT hr = wil::GetCurrentDirectoryW(workingDir);
	if (FAILED(hr)) {
		Logger::Get().ComError("wil::GetCurrentDirectoryW 失败", hr);
		_Status(UpdateStatus::ErrorWhileDownloading);
		co_return;
	}

	if (!Win32Helper::LaunchExe(
		workingDir + L"\\Updater.exe",
		MAGPIE_VERSION.ToString<wchar_t>(),
		true, true
	)) {
		Logger::Get().Error("启动 Updater.exe 失败");
		_Status(UpdateStatus::ErrorWhileDownloading);
		co_return;
	}

	App::Get().Quit();
}

void UpdateService::EnteringAboutPage() {
	if (_status == UpdateStatus::NoUpdate || _status == UpdateStatus::ErrorWhileChecking) {
		_Status(UpdateStatus::Pending);
	}
}

void UpdateService::Cancel() {
	switch (_status) {
	case UpdateStatus::Pending:
	case UpdateStatus::Checking:
	case UpdateStatus::Installing:
		// 不支持取消
		assert(false);
		break;
	case UpdateStatus::NoUpdate:
	case UpdateStatus::ErrorWhileChecking:
	case UpdateStatus::Available:
	case UpdateStatus::ErrorWhileDownloading:
		_Status(UpdateStatus::Pending);
		break;
	case UpdateStatus::Downloading:
		_downloadCancelled = true;
		{
			std::shared_ptr<DownloadAttemptWatchdog> watchdog;
			{
				std::scoped_lock lock(s_activeWatchdogMutex);
				watchdog = s_activeWatchdog.lock();
			}
			if (watchdog) {
				watchdog->CancelByUser();
			}
		}
		break;
	default:
		break;
	}
}

void UpdateService::_Status(UpdateStatus value) {
	if (_status == value) {
		return;
	}

	_status = value;
	StatusChanged.Invoke(value);
}

fire_and_forget UpdateService::_Timer_Tick(ThreadPoolTimer const& timer) {
	if (timer) {
		co_await App::Get().Dispatcher();
	}

	AppSettings& settings = AppSettings::Get();
	
	using namespace std::chrono;
	system_clock::time_point now = system_clock::now();
	// 自动检查更新的间隔为 1 天
	if (duration_cast<days>(now - settings.UpdateCheckDate()).count() < 1) {
		co_return;
	}

	settings.UpdateCheckDate(now);
	CheckForUpdatesAsync(true);
}

void UpdateService::_StartTimer() {
	// 每小时检查一次剩余时间
	_timer = ThreadPoolTimer::CreatePeriodicTimer(
		{ this, &UpdateService::_Timer_Tick },
		1h
	);
}

void UpdateService::_StopTimer() {
	_timer.Cancel();
	_timer = nullptr;
}

void UpdateService::_AppSettings_IsAutoCheckForUpdatesChanged(bool value) {
	if (value) {
		_StartTimer();
	} else {
		_StopTimer();
	}
}

void UpdateService::_MainWindow_Destroyed() {
	EnteringAboutPage();

	if (_status == UpdateStatus::Available) {
		_Status(UpdateStatus::Pending);
	}
}

}
