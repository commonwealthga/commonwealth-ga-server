#include "src/ControlServer/TcpSession/TcpSession.hpp"
#include "src/ControlServer/NodeRegistry/NodeRegistry.hpp"
#include "src/Shared/NetAddress.hpp"
#include "src/ControlServer/ChatSession/ChatSession.hpp"
#include "src/ControlServer/ChatSession/ChatCommand.hpp"
#include "src/ControlServer/Database/Database.hpp"
#include "src/ControlServer/Auth/LoginAuth.hpp"
#include "src/ControlServer/Constants/DeviceIds.hpp"
#include "src/ControlServer/Loadouts/ArmorLoadouts.hpp"
#include "src/ControlServer/MapGameInfo/MapGameInfo.hpp"
#include "src/ControlServer/MatchmakingService/TicketInfoEncoder.hpp"
#include "src/ControlServer/TeamService/TeamService.hpp"
#include "src/ControlServer/EventService/EventService.hpp"
#include "src/ControlServer/MatchmakingService/RuntimeStats.hpp"
#include "src/ControlServer/MatchmakingService/RoleWeightedSplit.hpp"
#include "src/ControlServer/MmrService/MmrService.hpp"
#include "src/ControlServer/SpectatorOverlay/SkillTreeCatalog.hpp"
#include "src/Shared/IpcProtocol.hpp"
#include <set>
#include <cstdio>
#include <map>
#include <array>
#include <cctype>
#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <utility>
#if defined(_WIN32)
#include <winsock2.h>
#include <iphlpapi.h>
//#include <ws2ipdef.h>
#elif defined(__APPLE__) || defined(__linux__)
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <cerrno>
//#include <arpa/inet.h>
#include <ifaddrs.h>
//#include <net/if.h>
//#include <sys/types.h>
#endif

// skal - helper function to collect local IP addresses
// please note this is currently untested on apple

namespace {

std::forward_list<asio::ip::address_v4> getLocalIPs() {

	std::forward_list<asio::ip::address_v4> Output;

	const auto addAddress=[&](int FourBytes) {
		const asio::ip::address_v4 address = asio::ip::make_address_v4(ntohl(FourBytes));
		if (address.is_unspecified()) {
			// shouldn't happen, safety
			Logger::Log("skal", "Some error when making address !?\n");
		} else if (address.is_loopback()) {
			// skip localhost
		} else {
			Logger::Log("skal", "Found local address: %s\n", address.to_string().c_str());	// skal: move to logger tcp once debug is done
			Output.push_front(address);
		}
	};

#if defined(_WIN32)

    ULONG bufLen = 15 * 1024;
		char* buffer = new char[bufLen];

		for (int nb_try = 0;;++nb_try) {

	    PIP_ADAPTER_ADDRESSES Addresses = (PIP_ADAPTER_ADDRESSES) buffer;

			switch (/*const ULONG err =*/ GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_MULTICAST|GAA_FLAG_SKIP_DNS_SERVER|GAA_FLAG_SKIP_FRIENDLY_NAME|GAA_FLAG_INCLUDE_ALL_INTERFACES, nullptr, Addresses, &bufLen)) {
				case ERROR_BUFFER_OVERFLOW:
					// re-allocate with given new size and re-try but only 3 times max
					delete[] buffer;
					if (nb_try>=3) return Output;	// abort - empty output
					buffer = new char[bufLen];
					break;

				case NO_ERROR:
					// walk the results and create our output
					for (PIP_ADAPTER_ADDRESSES AddressBlock=&*Addresses;AddressBlock;AddressBlock=AddressBlock->Next) {
						if (AddressBlock->OperStatus!=IfOperStatusUp) continue;	// skip interfaces that are not UP
						for (PIP_ADAPTER_UNICAST_ADDRESS AddressInfo=AddressBlock->FirstUnicastAddress;AddressInfo;AddressInfo=AddressInfo->Next) {
							const SOCKET_ADDRESS& Address=AddressInfo->Address;
							// we requested only ipv4 but better safe than sorry
							if (Address.lpSockaddr->sa_family != AF_INET) continue;
							// add to the output (this skips loopback)
							addAddress(reinterpret_cast<sockaddr_in*>(Address.lpSockaddr)->sin_addr.s_addr);
						}
					}
					delete[] buffer;
					return Output;

				default:
					// unknown error, abort - empty output
					delete[] buffer;
					return Output;
			}
		}

#elif defined(__APPLE__) || defined(__linux__)

    ifaddrs* Addresses = nullptr;
    if (getifaddrs(&Addresses) == -1) return Output;
    for (ifaddrs* AddressIT = Addresses;AddressIT;AddressIT=AddressIT->ifa_next) {
			// per 'man getifaddrs' ifa_addr MAY be nullptr
			// also skip interfaces that are not UP
			if ((AddressIT->ifa_addr == nullptr)||((AddressIT->ifa_flags & IFF_UP) == 0)) continue;
			// skip anything that is not IPv4
			if (AddressIT->ifa_addr->sa_family != AF_INET) continue;
			// add to the output (this skips loopback)
			addAddress(reinterpret_cast<sockaddr_in*>(AddressIT->ifa_addr)->sin_addr.s_addr);
    }
    freeifaddrs(Addresses);
    return Output;

#else
	#error "unsupported system as of now"
#endif

}

bool detectExternalIP(asio::io_context& io_context, std::string& output) {
	output.clear();
	const auto failed=[&](const std::string& msg) {
		Logger::Log("config", "%s\n", msg.c_str());
		return false;
	};
	try {
		static constexpr unsigned MinIPChars = 7u;	//  x.x.x.x
		static constexpr unsigned MaxIPChars = 15u;	//  xxx.xxx.xxx.xxx
		asio::ip::tcp::resolver resolver(io_context);
		auto endpoints = resolver.resolve("namaste.ovh", "80");	// skal - this could go in some settings instead
		asio::ip::tcp::socket socket(io_context);
		asio::connect(socket, endpoints);
		const std::string query = "GET /ip.php HTTP/1.1\r\nHost: namaste.ovh\r\nConnection: close\r\n\r\n";
		asio::write(socket, asio::buffer(query));
		char Char;
		std::string Line; Line.reserve(512);
		unsigned ContentLength = 0;
		for(;;) {
			Line.clear();
			for(;;) {
				try { if(1 != asio::read(socket, asio::buffer(&Char,1u))) return failed("read error 1"); } catch(std::exception&) { return failed("read error 2"); }
				if (Char == '\r') continue;
				if (Char == '\n') break;
				Line += Char;
			}
			if (Line.empty()) {
				// empty line means what follows would be the body, which in turns mean we MUST have got content-length
				if (ContentLength == 0) return failed("invalid HTTP reply: could not find content-length");
				// read the body - must be 'content-length' bytes (which we checked before is <= 15)
				char ReplyArray[MaxIPChars+1]={0};
				try { if (ContentLength != asio::read(socket, asio::buffer(ReplyArray, ContentLength))) return failed("read error 3"); } catch(std::exception&) { return failed("read error 4"); }
				ReplyArray[ContentLength] = 0;
				const std::string IPStr(ReplyArray, ContentLength);
				asio::error_code Error;
				const asio::ip::address_v4 address = asio::ip::make_address_v4(IPStr, Error);
				if (Error || address.is_unspecified()) {
					return failed("error decoding HTTP reply");
				} else {
					output = IPStr;
					Logger::Log("config", "public IP detected: %s\n", output.c_str());
					return true;
				}
			}
			static const std::string ContentLengthHdr = "Content-Length: ";
			static constexpr int ContentLengthHdrSz = 16;
			if (Line.compare (0, ContentLengthHdrSz, ContentLengthHdr) == 0) {
				const std::string ContentLengthStr = Line.substr(ContentLengthHdrSz);
				try { ContentLength = std::stoi(ContentLengthStr); }
				catch(std::exception&) { return failed("invalid HTTP reply: could not decode content-length value"); }
				// we only expect a small text blob containg our IP, so content-length shouldnt be over 'MaxIPChars' chars (and above 'MinIPChars')
				if ((ContentLength < MinIPChars)||(ContentLength > MaxIPChars)) return failed("unexpected reply content, length not 7<.<15");
			}
		}
	}
	catch (std::exception&) {
		return failed("error fetching public IP");
	}
}

}	// namespace

// True when the queue has at least one map the account can play — base-game,
// or locked behind a pack in `installed` (ga_user_dlc, launcher/admin-set).
// A pool-less queue is always playable. Used by the GET_TICKET_INFO queue
// filter and the solo MATCH_JOIN gate; the team gate instead requires a map
// the WHOLE party owns (see the MATCH_JOIN handler).
static bool QueuePlayableWithDlc(const QueueConfig& cfg,
                                 const std::vector<int64_t>& installed) {
	if (cfg.map_pool.empty()) return true;
	for (const auto& m : cfg.map_pool) {
		if (!m.dlc_id) return true;
		for (int64_t id : installed)
			if (id == *m.dlc_id) return true;
	}
	return false;
}

// ---------------------------------------------------------------------------
// TcpSession static member definitions
// ---------------------------------------------------------------------------

std::mutex TcpSession::sessions_mutex_;
std::map<std::string, std::weak_ptr<TcpSession>> TcpSession::g_sessions_;
std::mutex TcpSession::pending_alliance_mutex_;
std::map<int64_t, int64_t> TcpSession::pending_alliance_invites_;
std::mutex TcpSession::pending_agency_mutex_;
std::map<int64_t, int64_t> TcpSession::pending_agency_invites_;
std::function<void()> TcpSession::on_need_home_map_;
std::string TcpSession::s_host_ = "127.0.0.1";
std::forward_list<TcpSession::net_info_t> TcpSession::s_nat_info_list;
uint16_t    TcpSession::s_chat_port_ = 9001;
bool        TcpSession::s_allow_duplicate_account_logins_ = false;
bool        TcpSession::s_require_password_verification_   = true;
std::string TcpSession::s_ban_spoof_mode_                = "silent";
int         TcpSession::s_ban_spoof_fallback_close_sec_  = 0;
int         TcpSession::s_kick_fallback_close_sec_       = 30;

// Tuned tighter than ChatSession's helper because this is the gating socket
// for re-login: dead peers MUST be reaped fast or the next attempt hits the
// "duplicate account" rejection. Detection ~25s: 10s idle + 3 probes * 5s.
// Tolerates a ~10s network blip before probing starts; declared dead at 25s.
void TcpSession::EnableKeepAlive() {
    std::error_code ec;
    socket_.set_option(asio::socket_base::keep_alive(true), ec);
    if (ec) {
        Logger::Log("tcp", "[TCP] set keep_alive failed: %s\n", ec.message().c_str());
        return;
    }
#ifndef _WIN32
    int fd = socket_.native_handle();
    int idle = 10, intvl = 5, count = 3;
    if (setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE,  &idle,  sizeof(idle))  < 0 ||
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl)) < 0 ||
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT,   &count, sizeof(count)) < 0) {
        Logger::Log("tcp", "[TCP] TCP_KEEPIDLE/INTVL/CNT tuning failed (errno=%d)\n", errno);
    }
#endif
}

namespace {

constexpr auto kFailedLoginCooldown = std::chrono::seconds(5);
std::mutex g_failed_login_cooldown_mutex;
std::map<std::string, std::chrono::steady_clock::time_point> g_failed_login_cooldowns;

bool IsLoginIpCoolingDown(const std::string& remote_ip) {
    if (remote_ip.empty()) {
        return false;
    }

    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(g_failed_login_cooldown_mutex);
    auto it = g_failed_login_cooldowns.find(remote_ip);
    if (it == g_failed_login_cooldowns.end()) {
        return false;
    }
    if (it->second <= now) {
        g_failed_login_cooldowns.erase(it);
        return false;
    }
    return true;
}

void MarkFailedLoginIp(const std::string& remote_ip) {
    if (remote_ip.empty()) {
        return;
    }

    std::lock_guard<std::mutex> lock(g_failed_login_cooldown_mutex);
    g_failed_login_cooldowns[remote_ip] =
        std::chrono::steady_clock::now() + kFailedLoginCooldown;
}

uint32_t FallbackClassMsgId(uint32_t profile_id) {
    switch (profile_id) {
        case GA_G::PROFILE_ID_ROBOTIC: return 15447;
        case GA_G::PROFILE_ID_ASSAULT: return 15448;
        case GA_G::PROFILE_ID_RECON:   return 15449;
        case GA_G::PROFILE_ID_MEDIC:   return 15450;
        default:                       return 22976;
    }
}

std::string TrimAsciiWhitespace(const std::string& s) {
    size_t first = 0;
    while (first < s.size() && std::isspace(static_cast<unsigned char>(s[first]))) {
        ++first;
    }
    size_t last = s.size();
    while (last > first && std::isspace(static_cast<unsigned char>(s[last - 1]))) {
        --last;
    }
    return s.substr(first, last - first);
}

bool IsPrintableAsciiUsername(const std::string& s) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (c < 0x20 || c > 0x7E) return false;
    }
    return true;
}

bool EqualsIgnoreAsciiCase(const std::string& a, const char* b) {
    size_t i = 0;
    for (; i < a.size() && b[i] != '\0'; ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb)) return false;
    }
    return i == a.size() && b[i] == '\0';
}

uint32_t ResolveClassMsgId(uint32_t profile_id, uint32_t fallback, const char* context) {
    const uint32_t profile_fallback = FallbackClassMsgId(profile_id);
    const uint32_t resolved_fallback =
        (profile_fallback != 22976 || fallback == 0) ? profile_fallback : fallback;
    sqlite3* db = Database::GetConnection();
    if (!db) {
        Logger::Log("tcp", "[TcpSession] %s: no DB for class_msg profile=%u, fallback=%u\n",
            context ? context : "class_msg", profile_id, resolved_fallback);
        return resolved_fallback;
    }

    sqlite3_stmt* stmt = nullptr;
    const int rc = sqlite3_prepare_v2(db,
        "SELECT COALESCE(name_msg_id, 0) FROM asm_data_set_bots WHERE bot_id = ? LIMIT 1",
        -1, &stmt, nullptr);
    if (rc != SQLITE_OK || !stmt) {
        Logger::Log("tcp", "[TcpSession] %s: class_msg prepare failed profile=%u fallback=%u err=%s\n",
            context ? context : "class_msg", profile_id, resolved_fallback, sqlite3_errmsg(db));
        if (stmt) sqlite3_finalize(stmt);
        return resolved_fallback;
    }

    sqlite3_bind_int(stmt, 1, static_cast<int>(profile_id));
    uint32_t class_msg_id = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        class_msg_id = static_cast<uint32_t>(sqlite3_column_int(stmt, 0));
    }
    sqlite3_finalize(stmt);

    if (class_msg_id == 0) {
        Logger::Log("tcp", "[TcpSession] %s: no class_msg row for profile=%u, fallback=%u\n",
            context ? context : "class_msg", profile_id, resolved_fallback);
        return resolved_fallback;
    }

    return class_msg_id;
}

uint32_t ResolveHomeMapGameId() {
    if (auto info = MapGameInfo::LookupByName("Dome3_VR_Arena_P")) {
        return info->map_game_id;
    }
    return 100005;
}

int ChooseVrHomeTaskForce(const InstanceInfo& home_instance,
                          uint32_t joining_profile_id,
                          const std::string& joining_session_guid) {
    if (home_instance.map_name != "Dome3_VR_Arena_P") {
        return 1;
    }

    struct TeamComposition {
        int players = 0;
        int same_class = 0;
    };

    TeamComposition team1;
    TeamComposition team2;
    for (const auto& row : InstanceRegistry::GetActivePlayersForInstance(home_instance.instance_id)) {
        if (row.guid == joining_session_guid) {
            continue;
        }

        TeamComposition& team = (row.task_force == 2) ? team2 : team1;
        team.players += 1;
        if (joining_profile_id != 0 && row.profile_id == joining_profile_id) {
            team.same_class += 1;
        }
    }

    int task_force = 1;
    if (team2.players < team1.players) {
        task_force = 2;
    } else if (team1.players == team2.players && team2.same_class < team1.same_class) {
        task_force = 2;
    }

    Logger::Log("tcp",
        "[TcpSession] VR join team balance: instance=%lld profile=%u team1=(players=%d class=%d) team2=(players=%d class=%d) -> tf=%d\n",
        (long long)home_instance.instance_id, joining_profile_id,
        team1.players, team1.same_class, team2.players, team2.same_class, task_force);
    return task_force;
}

bool SendProfileUiRefresh(int64_t instance_id, const std::string& session_guid, int item_profile_id,
                          uint64_t refresh_token, const char* reason) {
    if (instance_id == 0) {
        return false;
    }

    nlohmann::json action;
    action["type"] = IpcProtocol::MSG_PLAYER_ACTION;
    action["session_guid"] = session_guid;
    action["action"] = "refresh_profile_ui";
    action["item_profile_id"] = item_profile_id;
    action["refresh_token"] = refresh_token;
    action["phase"] = reason ? reason : "unknown";
    const bool ok = IpcServer::SendToInstance(instance_id, action.dump());
    Logger::Log("loadout",
        "[TcpSession] profile_switch refresh_profile_ui %s instance=%lld send=%d guid=%s itemProf=%d token=%llu\n",
        reason ? reason : "unknown", (long long)instance_id, (int)ok, session_guid.c_str(),
        item_profile_id, (unsigned long long)refresh_token);
    return ok;
}

}  // namespace

// Sites are copied out of the config at Init so the reply builders and the login
// handler share one decision. Keeping the ControlServerConfig type itself (rather
// than re-implementing site resolution here) means placement and the login reply
// can never disagree about which site a client is on.
static ControlServerConfig g_site_config;

// Which site this session was assigned. Written during login, read by every reply
// that has to name a site.
// ga_user_preferences key for the player's region choice. Values are the retail
// SYS_SITE_ID ids, stored as decimal text like every other preference.
static constexpr const char* kSitePreferenceKey = "sys_site_id";


int TcpSession::SiteOfSession(const std::string& session_guid) {
	if (session_guid.empty()) return 0;
	std::lock_guard<std::mutex> lock(sessions_mutex_);
	auto it = g_sessions_.find(session_guid);
	if (it == g_sessions_.end()) return 0;
	auto session = it->second.lock();
	return session ? session->site_id_ : 0;
}

std::vector<int> TcpSession::PreferredSitesOf(const std::vector<std::string>& session_guids) {
	// Weighted by how many players want each site, so a 4-player party in one
	// region outvotes a single player elsewhere. Ties keep the order of first
	// appearance, which makes the decision reproducible.
	std::vector<std::pair<int, int>> counts;   // site, votes (in first-seen order)
	for (const auto& guid : session_guids) {
		const int site = SiteOfSession(guid);
		if (site <= 0) continue;
		bool seen = false;
		for (auto& entry : counts) {
			if (entry.first == site) { ++entry.second; seen = true; break; }
		}
		if (!seen) counts.push_back({site, 1});
	}
	std::stable_sort(counts.begin(), counts.end(),
	                 [](const std::pair<int, int>& a, const std::pair<int, int>& b) {
	                     return a.second > b.second;
	                 });
	std::vector<int> out;
	for (const auto& entry : counts) out.push_back(entry.first);
	return out;
}

void TcpSession::SetHomeMapSpawner(std::function<void()> cb) {
    on_need_home_map_ = std::move(cb);
}

void TcpSession::EnsureHomeMapWarm(const char* reason) {
    if (!on_need_home_map_) return;
    auto home = InstanceRegistry::GetHomeInstance();
    if (home) return;  // STARTING or READY already exists; spawner would no-op.
    Logger::Log("tcp", "[TcpSession] EnsureHomeMapWarm: spawning on demand (%s)\n",
        reason ? reason : "unspecified");
    on_need_home_map_();
}

void TcpSession::ReloadSiteConfig(const ControlServerConfig& cfg) {
	g_site_config.sites          = cfg.sites;
	g_site_config.fallback_order = cfg.fallback_order;
	Logger::Log("tcp", "[TcpSession] site config reloaded: %zu site(s)\n",
		g_site_config.Sites().size());
}

bool TcpSession::Init (asio::io_context& io_context, const ControlServerConfig& cfg) {
	g_site_config.sites          = cfg.sites;
	g_site_config.fallback_order = cfg.fallback_order;
	if (!SetNetworkConfig(io_context, cfg.host, cfg.chat_port, cfg.nat_networks, cfg.nat_ip)) return false;
	SetLoginPolicy(cfg.allow_duplicate_account_logins,
															cfg.require_password_verification);
	SetModerationConfig(cfg.ban_spoof.mode,
																	cfg.ban_spoof.fallback_close_sec,
																	cfg.kick.fallback_close_sec);
	return true;
}

bool TcpSession::SetNetworkConfig(asio::io_context& io_context, const std::string& host, uint16_t chat_port, const std::string& local_nets_str, const std::string& default_nat_ip_str) {
	// skal add support to external IP auto-detection
	if (host.empty() || (host == "auto")) {
		if (!detectExternalIP(io_context, s_host_)) return false;
	} else {
		// otherwise 'host' _must_ be an IP for the UE messages -> possibly needs resolving
		asio::error_code Error;
		asio::ip::address_v4 host_adr = asio::ip::make_address_v4(host, Error);
		if (Error || host_adr.is_unspecified()) {
			Logger::Log("config", "'host' is not an IP, trying to resolve it\n");
			asio::ip::tcp::resolver resolver(io_context);
			auto endpoints = resolver.resolve(asio::ip::tcp::v4(), host, "");
			switch (endpoints.size()) {
				case 0:
					Logger::Log("config", "Could not resolve host into an address: '%s'\n", host.c_str());
					return false;
				case 1:
					s_host_ = endpoints.begin()->endpoint().address().to_string();
					break;
				default:
					Logger::Log("config", "Could not resolve host into a single address (multiple results found): '%s'\n", host.c_str());
					return false;
			}
		} else {
			s_host_ = host;
		}
		Logger::Log("config", "Public address: %s\n", s_host_.c_str());
	}
	s_chat_port_ = chat_port;
	// skal - NAT support
	if (!local_nets_str.empty()) {
		// obtain local IPs list
		const std::forward_list<asio::ip::address_v4> local_ip_list = getLocalIPs();
		const auto countLocalIPs=[&]() -> int {
			int Count = 0;
			#pragma GCC diagnostic push
			#pragma GCC diagnostic ignored "-Wunused-variable"
			for (const auto& ip: local_ip_list) ++Count;
			#pragma GCC diagnostic pop
			return Count;
		};
		// default NAT ip
		asio::ip::address_v4 default_nat_ip;
		if (!default_nat_ip_str.empty()) {
			// the global NAT ip if aplicable
			asio::error_code Error;
			default_nat_ip = asio::ip::make_address_v4(default_nat_ip_str, Error);
			if (Error) {
				Logger::Log("config", "invalid default nat address: %s\n", default_nat_ip_str.c_str());
			} else {
				Logger::Log("config", "default nat address: %s\n", default_nat_ip_str.c_str());
			}
		} else if (countLocalIPs () == 1) {
			default_nat_ip = local_ip_list.front();
			Logger::Log("config", "default nat address: %s\n", default_nat_ip.to_string().c_str());
		} else {
			Logger::Log("config", "no default nat address\n");
		}
		// lambda to match a network to one of the local IPs or fallback to the default one
		const auto getLocalIP = [&](const asio::ip::network_v4& net) -> const asio::ip::address_v4& {
				for (const asio::ip::address_v4& local_ip : local_ip_list) {
					const asio::ip::address_v4_range range = net.hosts();
					if (range.find (local_ip) != range.end()) return local_ip;
				}
				return default_nat_ip;
		};
		// parse local_nets_str
		//	string is supposed to be a coma-separated list of ip4 networks such as 172.20.0.0/16 or 192.168.0.0/255.255.255.0
		//	(any notation that asio understands)
		//
		// we then match those with our local IPs and build the working NAT list
		// any network that doesn't match any of the local IPs is associated the default NAT IP if we have one or a warning is issued
		// because it most likely means a mistake in the configuration
		//
		const auto isSpace=[](char Char) -> bool {
			return (Char == ' ') || (Char == '\t');
		};
		const auto tryParseNet = [&](std::size_t from, std::size_t to) {
			while((from <= to) && isSpace (local_nets_str[from])) ++from;
			if (from == to) return;
			while((to > 0) && isSpace (local_nets_str[to-1])) --to;
			const std::string net_str = local_nets_str.substr(from, to - from);
			asio::error_code Error;
			asio::ip::network_v4 net = asio::ip::make_network_v4(net_str, Error);
			if (Error) {
				Logger::Log("config", "Invalid network: '%s'\n", net_str.c_str());
			}
			else {
				//Logger::Log("skal", "NAT network: %s\n", net_str.c_str());	// remove once debug is done
				const asio::ip::address_v4& local_ip = getLocalIP(net);
				if (local_ip.is_unspecified()) {
					Logger::Log("config", "local net %s doesn't match any local IP and no default NAT IP was given in the config\n", net_str.c_str());
				} else {
					/*if (&local_ip==&default_nat_ip) {
						Logger::Log("skal", "local net %s <-> local IP %s\n", net_str.c_str(), local_ip.to_string().c_str());	// remove once debug is done
					} else {
						Logger::Log("skal", "local net %s <-> default IP %s\n", net_str.c_str(), local_ip.to_string().c_str());	// remove once debug is done
					}*/
					s_nat_info_list.push_front({net.hosts(),local_ip});
				}
			}
		};
		std::size_t from = 0;
		for (std::size_t i = 0; i < local_nets_str.size(); ++i) {
			if (local_nets_str[i] == ',') {
				tryParseNet(from, i);
				from = i + 1;
			}
		}
		if (from <= local_nets_str.size())
			tryParseNet(from, local_nets_str.size());
	}
	return true;
}

void TcpSession::SetLoginPolicy(bool allow_duplicate_account_logins,
                               bool require_password_verification) {
    s_allow_duplicate_account_logins_ = allow_duplicate_account_logins;
    s_require_password_verification_  = require_password_verification;
}

void TcpSession::SetModerationConfig(const std::string& ban_spoof_mode,
                                     int ban_spoof_fallback_close_sec,
                                     int kick_fallback_close_sec) {
    s_ban_spoof_mode_               = ban_spoof_mode;
    s_ban_spoof_fallback_close_sec_ = ban_spoof_fallback_close_sec;
    s_kick_fallback_close_sec_      = kick_fallback_close_sec;
}

// ---------------------------------------------------------------------------
// TcpSession registry
// ---------------------------------------------------------------------------

void TcpSession::RegisterSession(const std::string& guid, std::weak_ptr<TcpSession> session) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    g_sessions_[guid] = session;
}

void TcpSession::UnregisterSession(const std::string& guid) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    g_sessions_.erase(guid);
}

void TcpSession::handle_socket_disconnect() {
    if (session_row_id_) {
        Database::FinalizeSession(session_row_id_);
        session_row_id_ = 0;
    }
    // Cancel any pending ACK wait timer.
    if (pending_ack_timer_) {
        pending_ack_timer_->cancel();
        pending_ack_timer_.reset();
    }
    if (session_guid_.empty()) {
        return;
    }

    // Reap the instance-side NetConnection now instead of waiting for the
    // engine's ~30s ConnectionTimeout — a zombie client that still sends UDP
    // heartbeats would never hit that timeout at all. PLAYER_CLOSE (state
    // flip + engine reap), NOT PLAYER_LEAVE: driving NetConnection__Cleanup
    // on a still-live connection crashes (see GSC_CHANGE_INSTANCE below).
    if (assigned_instance_id_ != 0) {
        nlohmann::json close_msg;
        close_msg["type"]           = IpcProtocol::MSG_PLAYER_CLOSE;
        close_msg["session_guid"]   = session_guid_;
        close_msg["register_token"] = active_register_token_;
        const bool ok = IpcServer::SendToInstance(assigned_instance_id_, close_msg.dump());
        Logger::Log("tcp", "[TcpSession] disconnect: PLAYER_CLOSE guid=%s instance=%lld send=%d\n",
            session_guid_.c_str(), (long long)assigned_instance_id_, (int)ok);
        if (!ok) {
            // Instance unreachable — keep the registry honest at least.
            InstanceRegistry::MarkInstancePlayerLeft(assigned_instance_id_, session_guid_);
        }
        assigned_instance_id_  = 0;
        active_register_token_ = 0;
    }

    MatchmakingService::RemovePlayer(session_guid_);
    TeamService::HandleDisconnect(session_guid_);
    UnregisterSession(session_guid_);
    IpcServer::ClearPendingAck(session_guid_);
    PlayerSessionStore::Unregister(session_guid_);
    session_guid_.clear();
}

bool TcpSession::HasLiveSession(const std::string& guid) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    auto it = g_sessions_.find(guid);
    return it != g_sessions_.end() && !it->second.expired();
}

int TcpSession::EvictStaleSession(const std::string& guid, const char* reason) {
    std::shared_ptr<TcpSession> s;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = g_sessions_.find(guid);
        if (it != g_sessions_.end()) {
            s = it->second.lock();
        }
    }
    Logger::Log("tcp", "[TcpSession] evicting stale session guid=%s live=%d reason=%s\n",
        guid.c_str(), s ? 1 : 0, reason ? reason : "unspecified");
    if (s) {
        // Single io_context thread — safe to tear the other session down inline.
        // Closing the socket makes its pending do_read fire with an error; the
        // error branch then no-ops because session_guid_ is already cleared.
        s->handle_socket_disconnect();
        std::error_code ignored;
        s->socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
        s->socket_.close(ignored);
    } else {
        MatchmakingService::RemovePlayer(guid);
        TeamService::HandleDisconnect(guid);
        UnregisterSession(guid);
        IpcServer::ClearPendingAck(guid);
    }
    // Both branches: guarantee the store row is gone so the caller's
    // GetByPlayerName loop always makes progress.
    PlayerSessionStore::Unregister(guid);
    return s ? 1 : 0;
}

// ---------------------------------------------------------------------------
// DeliverGameEvent -- route IPC GAME_EVENT to the correct TcpSession
// ---------------------------------------------------------------------------

void TcpSession::DeliverGameEvent(const std::string& session_guid, const nlohmann::json& j) {
    std::shared_ptr<TcpSession> session;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = g_sessions_.find(session_guid);
        if (it == g_sessions_.end()) {
            Logger::Log("ipc", "[TcpSession] DeliverGameEvent: no session for guid=%s -- dropped\n",
                session_guid.c_str());
            return;
        }
        session = it->second.lock();
        if (!session) {
            g_sessions_.erase(it);
            Logger::Log("ipc", "[TcpSession] DeliverGameEvent: expired session guid=%s -- dropped\n",
                session_guid.c_str());
            return;
        }
    }

    std::string subtype = j.value("subtype", "");

    if (subtype == "spawn") {
        int pawn_id = j.value("pawn_id", 0);
        // Remembered so control-server-side tooling (-components) can push
        // inventory records without waiting for a game event to carry a pawn.
        if (pawn_id != 0) session->last_pawn_id_ = pawn_id;
        session->item_profile_id_ = j.value("item_profile_id", 0);
        const int64_t character_id = session->selected_character_id_;
        Logger::Log("ipc", "[TcpSession] DeliverGameEvent: spawn pawn_id=%d item_profile_id=%d char=%lld guid=%s\n",
            pawn_id, (int)session->item_profile_id_, (long long)character_id, session_guid.c_str());
        if (pawn_id != 0 && character_id != 0) {
            session->send_inventory_clear(pawn_id, character_id);
        }
        session->send_inventory_response(pawn_id, character_id);
        // Push the character's skill-tree allocation so the in-game skill UI
        // renders the saved state. Client caches the response; opening the
        // skill screen then doesn't require a server round-trip. A later
        // SendCharacterSkillMarshal RPC (when supported) can trigger another
        // push if the data becomes stale.
        session->send_player_skills_response();

        // Replay persisted quest state once per character. The client's tracker
        // starts empty on every connect, so without this a finished quest is
        // re-offered by its giver (and re-accepting it fails). Spawn is the
        // point we know the client is fully in-world — same reason inventory and
        // skills go out here.
        if (character_id != 0 && session->quests_synced_for_character_ != character_id) {
            session->quests_synced_for_character_ = character_id;
            session->send_quest_state_sync();
        }
    }
    else if (subtype == "beacon_pickup") {
        int pawn_id            = j.value("pawn_id", 0);
        int device_id          = j.value("device_id", 0);
        int inventory_id       = j.value("inventory_id", 0);
        int equip_slot_value_id = j.value("equip_slot_value_id", 0);
        int item_profile_id    = j.value("item_profile_id", 1);
        Logger::Log("ipc", "[TcpSession] DeliverGameEvent: beacon_pickup pawn=%d dev=%d inv=%d slot=%d profile=%d\n",
            pawn_id, device_id, inventory_id, equip_slot_value_id, item_profile_id);
        session->send_beacon_pickup_response(pawn_id, device_id, inventory_id, equip_slot_value_id, item_profile_id);
    }
    else if (subtype == "beacon_remove") {
        int pawn_id      = j.value("pawn_id", 0);
        int inventory_id = j.value("inventory_id", 0);
        Logger::Log("ipc", "[TcpSession] DeliverGameEvent: beacon_remove pawn=%d inv=%d\n",
            pawn_id, inventory_id);
        session->send_beacon_remove_response(pawn_id, inventory_id);
    }
    else if (subtype == "possess_show_loadout") {
        int pawn_id = j.value("pawn_id", 0);
        std::vector<TcpSession::LoadoutItem> items;
        if (j.contains("devices") && j["devices"].is_array()) {
            for (const auto& d : j["devices"]) {
                TcpSession::LoadoutItem it{};
                it.device_id     = d.value("device_id", 0);
                it.inventory_id  = d.value("inventory_id", 0);
                it.quality       = d.value("quality", 1162);
                it.slot_value_id = d.value("slot_value_id", 0);
                if (it.device_id != 0 && it.inventory_id != 0 && it.slot_value_id != 0) {
                    items.push_back(it);
                }
            }
        }
        Logger::Log("ipc", "[TcpSession] DeliverGameEvent: possess_show_loadout pawn=%d items=%d\n",
            pawn_id, (int)items.size());
        session->send_loadout_inventory_response(pawn_id, items);
    }
    else if (subtype == "consumable_unequip") {
        // A used ES13 consumable: drop it from the saved loadout and move just
        // that record to the bag on the client. The inventory row stays, so the
        // client's record count keeps matching r_ItemCount.
        int     pawn_id      = j.value("pawn_id", 0);
        int     inventory_id = j.value("inventory_id", 0);
        int64_t character_id = session->selected_character_id_;
        Logger::Log("ipc", "[TcpSession] DeliverGameEvent: consumable_unequip pawn=%d char=%lld inv=%d\n",
            pawn_id, (long long)character_id, inventory_id);
        if (pawn_id != 0 && character_id != 0 && inventory_id != 0) {
            PlayerSessionStore::UnequipConsumable(character_id, inventory_id);
            session->send_inventory_record_to_bag(pawn_id, character_id, inventory_id);
        }
    }
    else if (subtype == "possess_restore_inventory") {
        int     pawn_id      = j.value("pawn_id", 0);
        int64_t character_id = j.value("character_id", (int64_t)0);
        Logger::Log("ipc", "[TcpSession] DeliverGameEvent: possess_restore_inventory pawn=%d char=%lld\n",
            pawn_id, (long long)character_id);
        if (pawn_id != 0 && character_id != 0) {
            session->send_inventory_response(pawn_id, character_id);
        }
    }
    else if (subtype == "skill_request") {
        Logger::Log("ipc", "[TcpSession] DeliverGameEvent: skill_request guid=%s\n",
            session_guid.c_str());
        session->send_player_skills_response();
    }
    else if (subtype == "skill_save") {
        int64_t character_id = j.value("character_id", (int64_t)0);
        int     pawn_id      = j.value("pawn_id", 0);
        if (j.contains("item_profile_id")) {
            int32_t ipid = j.value("item_profile_id", 0);
            if (ipid >= 0) session->item_profile_id_ = ipid;
        }
        std::vector<SkillRow> skills;
        if (j.contains("skills") && j["skills"].is_array()) {
            for (const auto& s : j["skills"]) {
                SkillRow r{};
                r.skill_group_id = s.value("skill_group_id", 0);
                r.skill_id       = s.value("skill_id", 0);
                r.points         = s.value("points", 0);
                if (r.skill_group_id && r.skill_id && r.points > 0)
                    skills.push_back(r);
            }
        }
        Logger::Log("ipc",
            "[TcpSession] DeliverGameEvent: skill_save char=%lld pawnId=%d rows=%d guid=%s\n",
            (long long)character_id, pawn_id, (int)skills.size(), session_guid.c_str());
        if (character_id != 0) {
            PlayerSessionStore::SetSkillsForCharacter(
                character_id, (int)session->item_profile_id_, skills);
            SkillTreeCatalog::InvalidateCache(character_id);
            // The node the player is on holds the previous allocation; refresh it so
            // its periodic write-back cannot restore what this save just replaced.
            IpcServer::SyncPlayerEquipmentToOwner(session->assigned_instance_id_,
                                                 session->user_id_, character_id,
                                                 "a skill save");
            // Same for the respec timestamp SetSkillsForCharacter just bumped.
            IpcServer::SyncPlayerCharacterColumns(session->assigned_instance_id_,
                                                  character_id);
        }
        // Echo current DB state so the UI's inbound 0x00A0 handler has
        // authoritative data whether this was a save or a request.
        session->send_player_skills_response();
		// Avoid a full SEND_INVENTORY blast here. Skill saves can happen while
		// the profile UI is open and the bag pool is 1000+ entries; repeatedly
		// rebuilding it tanks the client. Equipment changes own inventory sync.
    }
    else if (subtype == "skill_respec") {
        int64_t character_id = j.value("character_id", (int64_t)0);
        int     pawn_id      = j.value("pawn_id", 0);
        Logger::Log("ipc", "[TcpSession] DeliverGameEvent: skill_respec char=%lld pawnId=%d\n",
            (long long)character_id, pawn_id);
        if (character_id != 0) {
            PlayerSessionStore::ClearSkillsForCharacter(
                character_id, (int)session->item_profile_id_);
            SkillTreeCatalog::InvalidateCache(character_id);
            IpcServer::SyncPlayerEquipmentToOwner(session->assigned_instance_id_,
                                                 session->user_id_, character_id,
                                                 "a respec");
            IpcServer::SyncPlayerCharacterColumns(session->assigned_instance_id_,
                                                  character_id);
        }
        // Echo the zeroed allocation to the client so the UI matches.
        session->send_player_skills_response();
		// Do not resend inventory for respec; skill response is authoritative
		// and equipment changes have their own inventory sync.
    }
    else if (subtype == "equip_save") {
        // Client's equip-screen save (RPC ServerAcceptNewProfileFromEquipScreen).
        // Payload shape:
        //   character_id, pawn_id, loadout_profile (1 today — loadout slots
        //   1..5 are a future-scope feature, we ignore the value for now),
        //   slot_to_inventory: { "equip_point": inventory_id, ... }  -- the
        //                        client's FTGEQUIP_SLOTS_STRUCT.SlotIndices[]
        //                        for engine equip-points 1..24 (weapons +
        //                        cosmetics).
        //   misc_items:         { "index": inventory_id, ... }  -- the
        //                        client's FTGEQUIP_SLOTS_STRUCT.MiscItems[],
        //                        which (hypothesis) carries armor equip
        //                        changes keyed by group-126 sort_order.
        //                        Indexing scheme is the open question for
        //                        Phase 4 swap-armor; this log line + the
        //                        per-entry breakdown above are what we use
        //                        to decode it from real packet data.
        // Validation + persistence lives in PlayerSessionStore.
        const int64_t character_id    = j.value("character_id", (int64_t)0);
        const int     pawn_id         = j.value("pawn_id", 0);
        const int     loadout_profile = j.value("loadout_profile", 1);
        std::map<int, int> slot_to_inventory;
        if (j.contains("slot_to_inventory") && j["slot_to_inventory"].is_object()) {
            for (auto it = j["slot_to_inventory"].begin(); it != j["slot_to_inventory"].end(); ++it) {
                const int equip_point  = std::atoi(it.key().c_str());
                const int inventory_id = it.value().get<int>();
                if (equip_point > 0 && inventory_id > 0) {
                    slot_to_inventory[equip_point] = inventory_id;
                }
            }
        }
        std::map<int, int> misc_items;
        if (j.contains("misc_items") && j["misc_items"].is_object()) {
            for (auto it = j["misc_items"].begin(); it != j["misc_items"].end(); ++it) {
                const int idx          = std::atoi(it.key().c_str());
                const int inventory_id = it.value().get<int>();
                if (inventory_id > 0) {
                    misc_items[idx] = inventory_id;
                }
            }
        }
        // Engine slots (6=Suit, 12=Helmet) the client explicitly blanked —
        // SlotIndices[slot]==0, a genuine "make this empty" signal, not
        // "didn't touch this slot". See CosmeticEquip::ClearSlot.
        std::set<int> cleared_cosmetic_slots;
        if (j.contains("cleared_cosmetic_slots") && j["cleared_cosmetic_slots"].is_array()) {
            for (const auto& v : j["cleared_cosmetic_slots"]) {
                if (v.is_number_integer()) cleared_cosmetic_slots.insert(v.get<int>());
            }
        }
        Logger::Log("armor",
            "[equip_save] char=%lld pawnId=%d loadout=%d slots=%zu misc=%zu cleared=%zu guid=%s\n",
            (long long)character_id, pawn_id, loadout_profile,
            slot_to_inventory.size(), misc_items.size(), cleared_cosmetic_slots.size(),
            session_guid.c_str());
        for (const auto& kv : slot_to_inventory) {
            Logger::Log("armor",
                "[equip_save]   SlotIndices[%d] = inv_id %d\n", kv.first, kv.second);
        }
        for (const auto& kv : misc_items) {
            Logger::Log("armor",
                "[equip_save]   MiscItems[%d]   = inv_id %d\n", kv.first, kv.second);
        }
        for (int slot : cleared_cosmetic_slots) {
            Logger::Log("armor",
                "[equip_save]   ClearedCosmeticSlot[%d]\n", slot);
        }

        if (character_id != 0) {
            const bool ok = PlayerSessionStore::SaveEquippedDevices(
                character_id, session->user_id_, session->selected_profile_id_,
                loadout_profile,
                slot_to_inventory, misc_items, cleared_cosmetic_slots);
            if (!ok) {
                Logger::Log("armor",
                    "[equip_save] REJECTED — DB state unchanged; client will resync from existing\n");
            }
			// The gameplay device rows only exist here — the DLL writes cosmetics
			// and armor locally but never the weapons — so a node hosting this
			// player keeps its pre-edit set until we send the new one down. Its
			// periodic write-back would otherwise restore the old loadout.
			IpcServer::SyncPlayerEquipmentToOwner(session->assigned_instance_id_,
			                                     session->user_id_, character_id,
			                                     "an equip-save");
			// Push the authoritative equipped set back regardless of
			// accept/reject — accept = client sees its save; reject = client's
			// optimistic UI gets corrected to what's actually persisted.
			if (pawn_id != 0) {
				session->send_inventory_clear(pawn_id, character_id);
				session->send_inventory_response(pawn_id, character_id);
			}
		}
	}
    else if (subtype == "profile_switch") {
        // Game-server has finished its atomic switch (revert + apply + IPC).
        // Control-server's job: persist new active profile, sync TcpSession
        // mirror, push refreshed inventory + skills so the client UI sees
        // the new build's stats and allocations.
        const int64_t character_id    = j.value("character_id", (int64_t)0);
        const int64_t instance_id      = j.value("instance_id", (int64_t)0);
        const int     pawn_id         = j.value("pawn_id", 0);
        const int     item_profile_id = j.value("item_profile_id", 1);
        Logger::Log("loadout",
            "[TcpSession] profile_switch char=%lld pawnId=%d itemProf=%d guid=%s\n",
            (long long)character_id, pawn_id, item_profile_id, session_guid.c_str());

        if (character_id != 0 && item_profile_id >= 1 && item_profile_id <= 5) {
            PlayerSessionStore::SetCurrentItemProfile(character_id, item_profile_id);
            session->item_profile_id_ = item_profile_id;
            // The node's ga_characters row still names the previous profile, and the
            // DLL never writes that column -- so without this the node's next
            // write-back would undo the switch on the master.
            IpcServer::SyncPlayerCharacterColumns(
                instance_id != 0 ? instance_id : session->assigned_instance_id_,
                character_id);
            // The only way a build changes mid-match (no mid-match respec --
            // see SkillTreeCatalog.hpp) -- drop the cached summary now so the
            // overlay's next poll picks up the new profile's points instead
            // of waiting out the cache's stale-backstop window.
            SkillTreeCatalog::InvalidateCache(character_id);

            if (pawn_id != 0) {
                // Clear-then-re-add so the client's m_InventoryMap entries get
                // fully rebuilt instead of merge-updated. The bar widget binds
                // to the per-profile slot data inside those entries; without
                // the wipe, stale "equipped in profile N" rows survive and
                // the bar keeps rendering old icons on full → empty switches.
                // Cheap (~12 bytes/record, batched) and mirrors the proven
                // disconnect+reconnect refresh shape.
                session->send_inventory_clear(pawn_id, character_id);
                session->send_inventory_response(pawn_id, character_id);
            }
            session->send_player_skills_response();

            if (instance_id != 0) {
                const uint64_t refresh_token = ++session->profile_refresh_token_;
                SendProfileUiRefresh(instance_id, session_guid, item_profile_id, refresh_token, "immediate");
            }
        }
    }
    else if (subtype == "quest") {
        int64_t character_id = j.value("character_id", (int64_t)0);
        int quest_id         = j.value("quest_id", 0);
        bool abandon         = j.value("abandon", false);

        Logger::Log("ipc", "[TcpSession] DeliverGameEvent: quest char=%lld quest=%d abandon=%d\n",
            (long long)character_id, quest_id, (int)abandon);

        if (abandon) {
            PlayerSessionStore::Quests().Abandon(character_id, quest_id);
            session->send_quest_abandon_response(quest_id);
        } else {
            std::string status = PlayerSessionStore::Quests().GetStatus(character_id, quest_id);
            if (status.empty()) {
                PlayerSessionStore::Quests().Accept(character_id, quest_id);
                session->send_quest_accept_response(quest_id);
            } else if (status == "active") {
                // Turn-in gate: every requirement must be satisfied. Collect
                // requirements read component stock — the same source the
                // client checks — so a player who already farmed the parts
                // hands in on the first interaction.
                std::vector<std::string> unmet;
                if (!Database::AreQuestRequirementsMet(session->user_id_, character_id,
                                                       quest_id, &unmet)) {
                    std::string why;
                    for (const auto& u : unmet) { if (!why.empty()) why += "; "; why += u; }
                    Logger::Log("quest",
                        "[TcpSession] quest %d turn-in REFUSED for char=%lld — %s\n",
                        quest_id, (long long)character_id, why.c_str());
                } else {
                    const int pawn_id = j.value("pawn_id", 0);

                    // Spend the Collect components BEFORE completing, so a
                    // failure to complete can't hand out a free reward. Stacks
                    // that hit zero are deleted and reported back here.
                    const auto depleted =
                        Database::ConsumeQuestRequirementItems(session->user_id_, quest_id);

                    PlayerSessionStore::Quests().Complete(character_id, quest_id);
                    session->send_quest_complete_response(quest_id);

                    if (pawn_id != 0) {
                        // Depleted stacks leave the client's map entirely (no
                        // "0 Units" ghost in the bag list); survivors just get a
                        // lower INSTANCE_COUNT.
                        session->send_component_removals(pawn_id, depleted);
                        session->send_component_refresh(pawn_id);
                    }

                    // Reward table. Several quests are the ONLY source of a
                    // component another quest needs (quest 30's table 285 ->
                    // item 6295, required by quest 28), so the reward roll is
                    // load-bearing — it feeds the next quest's Collect stock.
                    session->credit_loot_table(Database::GetQuestRewardLootTableId(quest_id),
                                               character_id, pawn_id, "quest reward");

                    // Restate r_ItemCount unconditionally. A turn-in can shrink
                    // the map (removals), grow it (a first-time reward
                    // component), or both in one go, and credit_loot_table only
                    // syncs when something actually dropped. Absolute value, so
                    // a redundant call costs nothing.
                    if (pawn_id != 0) {
                        session->sync_item_count(character_id);
                    }
                }
            } else {
                // Already complete -- ignore
                Logger::Log("ipc", "[TcpSession] DeliverGameEvent: quest already complete, ignored\n");
            }
        }
    }
    else if (subtype == "quest_kill_credit") {
        // One bot of `bot_id` died to this player's task force. The DLL sends
        // one event per player on that task force (retail credits kills
        // team-wide — TgPawn.uc passes the TaskForce, not the killer).
        const int64_t character_id = j.value("character_id", (int64_t)0);
        const int     bot_id       = j.value("bot_id", 0);

        if (character_id == 0 || bot_id <= 0) {
            Logger::Log("quest",
                "[TcpSession] quest_kill_credit: bad payload char=%lld bot=%d — ignored\n",
                (long long)character_id, bot_id);
        } else {
            const auto moved = Database::CreditKillQuestRequirements(character_id, bot_id);
            for (const auto& pr : moved) {
                session->send_quest_requirement_progress_response(
                    pr.quest_id, pr.quest_requirement_id, pr.count);
            }
            if (!moved.empty()) {
                Logger::Log("quest",
                    "[TcpSession] quest_kill_credit char=%lld bot=%d -> %zu requirement(s) updated\n",
                    (long long)character_id, bot_id, moved.size());
            }

            // Component drop: roll the dead bot's loot table and grant what
            // falls out (inventory record + r_ItemCount bump + quest toast).
            const int pawn_id = j.value("pawn_id", 0);
            session->credit_loot_table(Database::GetBotLootTableId(bot_id),
                                       character_id, pawn_id, "bot kill");
        }
    }
    else if (subtype == "quest_volume_use") {
        // The player pressed Use on an omega volume. The DLL reports every
        // press without knowing whether a quest wants it — quest state lives
        // here, same division of labour as quest_kill_credit.
        const int64_t character_id = j.value("character_id", (int64_t)0);
        const int     ui_volume_id = j.value("ui_volume_id", 0);

        if (character_id == 0 || ui_volume_id <= 0) {
            Logger::Log("quest",
                "[TcpSession] quest_volume_use: bad payload char=%lld volume=%d — ignored\n",
                (long long)character_id, ui_volume_id);
        } else {
            const auto moved = Database::CreditVolumeQuestRequirements(character_id, ui_volume_id);
            for (const auto& pr : moved) {
                session->send_quest_requirement_progress_response(
                    pr.quest_id, pr.quest_requirement_id, pr.count);
            }
            if (!moved.empty()) {
                Logger::Log("quest",
                    "[TcpSession] quest_volume_use char=%lld volume=%d -> %zu requirement(s) updated\n",
                    (long long)character_id, ui_volume_id, moved.size());
            }
        }
    }
    else {
        Logger::Log("ipc", "[TcpSession] DeliverGameEvent: unknown subtype=%s\n", subtype.c_str());
    }
}

// ---------------------------------------------------------------------------
// DeliverPlayerAction -- forward a PLAYER_ACTION IPC to the game-DLL instance
// the player is currently assigned to. Mirrors DeliverGameEvent's locking
// pattern. Silent on failure (logged on the "chat-command" channel).
// ---------------------------------------------------------------------------

bool TcpSession::DeliverPlayerAction(const std::string& session_guid, const nlohmann::json& payload) {
    std::shared_ptr<TcpSession> session;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = g_sessions_.find(session_guid);
        if (it == g_sessions_.end()) {
            Logger::Log("chat-command", "[ChatCmd] DeliverPlayerAction: no TcpSession for guid=%s\n",
                session_guid.c_str());
            return false;
        }
        session = it->second.lock();
        if (!session) {
            g_sessions_.erase(it);
            Logger::Log("chat-command", "[ChatCmd] DeliverPlayerAction: expired TcpSession for guid=%s\n",
                session_guid.c_str());
            return false;
        }
    }
    if (session->assigned_instance_id_ == 0) {
        Logger::Log("chat-command", "[ChatCmd] DeliverPlayerAction: guid=%s has no assigned instance\n",
            session_guid.c_str());
        return false;
    }
    bool ok = IpcServer::SendToInstance(session->assigned_instance_id_, payload.dump());
    if (!ok) {
        Logger::Log("chat-command", "[ChatCmd] DeliverPlayerAction: guid=%s instance=%lld send=0\n",
            session_guid.c_str(), (long long)session->assigned_instance_id_);
    }
    return ok;
}

bool TcpSession::AdminMovePlayerToInstance(const std::string& session_guid,
                                           int64_t target_instance_id,
                                           int target_task_force,
                                           int64_t source_instance_id,
                                           int source_task_force,
                                           std::string& message) {
    if (target_instance_id == 0) {
        message = "missing target_instance_id";
        return false;
    }
    if (target_task_force != 1 && target_task_force != 2) {
        message = "target_task_force must be 1 or 2";
        return false;
    }

    std::shared_ptr<TcpSession> session;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = g_sessions_.find(session_guid);
        if (it == g_sessions_.end()) {
            message = "player session not found";
            return false;
        }
        session = it->second.lock();
        if (!session) {
            g_sessions_.erase(it);
            message = "player session expired";
            return false;
        }
    }

    auto target = InstanceRegistry::GetInstanceById(target_instance_id);
    if (!target) {
        message = "target instance not found";
        return false;
    }
    if (target->state != "READY") {
        message = "target instance is not READY";
        return false;
    }

    int64_t current_instance_id = session->assigned_instance_id_;
    if (current_instance_id == 0 && source_instance_id != 0) {
        current_instance_id = source_instance_id;
    }

    if (current_instance_id == target_instance_id) {
        if (source_task_force == target_task_force) {
            message = "already on requested side";
            return true;
        }

        nlohmann::json action;
        action["type"] = IpcProtocol::MSG_PLAYER_ACTION;
        action["session_guid"] = session_guid;
        action["action"] = "change_team";
        action["args"] = {
            {"target", target_task_force == 1 ? "attackers" : "defenders"}
        };

        bool ok = IpcServer::SendToInstance(current_instance_id, action.dump());
        if (!ok) {
            message = "failed to send change_team action";
            return false;
        }

        InstanceRegistry::UpdateInstancePlayerTaskForce(current_instance_id, session_guid,
            target_task_force);
        message = "team change requested";
        return true;
    }

    if (current_instance_id != 0) {
        InstanceRegistry::MarkInstancePlayerLeft(current_instance_id, session_guid);
    }

    Logger::Log("tcp", "[TcpSession] Admin move player %s from instance=%lld to instance=%lld tf=%d\n",
        session_guid.c_str(), (long long)current_instance_id, (long long)target_instance_id,
        target_task_force);
    session->initiate_player_register_for_target(*target, target_task_force);
    message = "instance move requested";
    return true;
}

bool TcpSession::ForceMissionExit(const std::string& session_guid,
                                  int64_t parent_instance_id,
                                  const char* reason) {
    if (session_guid.empty() || parent_instance_id == 0) {
        return false;
    }

    std::shared_ptr<TcpSession> session;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = g_sessions_.find(session_guid);
        if (it == g_sessions_.end()) {
            InstanceRegistry::MarkInstancePlayerLeft(parent_instance_id, session_guid);
            Logger::Log("tcp",
                "[TcpSession] ForceMissionExit: no TcpSession for guid=%s parent=%lld reason=%s\n",
                session_guid.c_str(), (long long)parent_instance_id,
                reason ? reason : "unspecified");
            return false;
        }
        session = it->second.lock();
        if (!session) {
            g_sessions_.erase(it);
            InstanceRegistry::MarkInstancePlayerLeft(parent_instance_id, session_guid);
            Logger::Log("tcp",
                "[TcpSession] ForceMissionExit: expired TcpSession for guid=%s parent=%lld reason=%s\n",
                session_guid.c_str(), (long long)parent_instance_id,
                reason ? reason : "unspecified");
            return false;
        }
    }

    if (session->assigned_instance_id_ != parent_instance_id) {
        InstanceRegistry::MarkInstancePlayerLeft(parent_instance_id, session_guid);
        Logger::Log("tcp",
            "[TcpSession] ForceMissionExit: guid=%s already assigned instance=%lld parent=%lld reason=%s\n",
            session_guid.c_str(), (long long)session->assigned_instance_id_,
            (long long)parent_instance_id, reason ? reason : "unspecified");
        return true;
    }

    session->route_from_mission_instance(parent_instance_id, reason);
    return true;
}

void TcpSession::route_from_mission_instance(int64_t parent_instance_id,
                                             const char* reason) {
    std::optional<InstanceInfo> parent;
    if (parent_instance_id != 0) {
        parent = InstanceRegistry::GetInstanceById(parent_instance_id);
    }
    if (parent && parent->is_home_map) {
        Logger::Log("tcp",
            "[TcpSession] Mission exit ignored for home instance=%lld guid=%s reason=%s\n",
            (long long)parent_instance_id, session_guid_.c_str(),
            reason ? reason : "unspecified");
        return;
    }

    std::optional<InstanceInfo> successor;
    bool tryContinue = false;
    if (parent && parent->end_mission_at != 0 && parent->queue_id != 0) {
        if (MatchmakingService::GetContinueInQueue(parent->queue_id)) {
            successor = InstanceRegistry::GetSuccessor(parent_instance_id);
            if (successor && successor->state == "READY") {
                const bool hasSeat = (successor->max_players == 0)
                    || (successor->player_count < successor->max_players);
                if (hasSeat) {
                    tryContinue = true;
                } else {
                    Logger::Log("tcp",
                        "[TcpSession] Successor %lld for parent=%lld is full (%d/%d) -- routing home instead\n",
                        (long long)successor->instance_id,
                        (long long)parent_instance_id,
                        successor->player_count, successor->max_players);
                }
            } else {
                Logger::Log("tcp",
                    "[TcpSession] No READY successor for parent=%lld (got %s) -- routing home instead\n",
                    (long long)parent_instance_id,
                    successor ? successor->state.c_str() : "<none>");
            }
        }
    }

    if (parent_instance_id != 0 && !session_guid_.empty()) {
        InstanceRegistry::MarkInstancePlayerLeft(parent_instance_id, session_guid_);
    }

    if (pending_ack_timer_) {
        pending_ack_timer_->cancel();
        pending_ack_timer_.reset();
        IpcServer::ClearPendingAck(session_guid_);
    }
    assigned_instance_id_      = 0;
    pending_match_instance_id_ = 0;
    pending_match_game_mode_.clear();

    if (tryContinue) {
        int tf = 1;
        auto cached = MatchmakingService::ConsumePreAssignedTeam(
            successor->instance_id, session_guid_);
        if (cached) {
            tf = *cached;
            Logger::Log("tcp",
                "[TcpSession] Continue-in-queue: pre-assigned tf=%d for %s on successor=%lld\n",
                tf, session_guid_.c_str(), (long long)successor->instance_id);
        } else {
            auto queue_cfg = MatchmakingService::GetQueueConfig(parent->queue_id);
            if (queue_cfg) {
                switch (queue_cfg->taskforce_policy) {
                    case TaskforcePolicy::Pinned1: tf = 1; break;
                    case TaskforcePolicy::Pinned2: tf = 2; break;
                    case TaskforcePolicy::Balanced: {
                        auto counts = InstanceRegistry::GetTeamCounts(successor->instance_id);
                        tf = (counts.first <= counts.second) ? 1 : 2;
                        break;
                    }
                    case TaskforcePolicy::BalancedPvp: {
                        auto roster =
                            InstanceRegistry::GetActivePlayersForInstance(successor->instance_id);
                        // Seed class counts (per-class term) and MMR sums
                        // (cost tie-break) alongside heal/size.
                        RoleWeightedSplit::TeamState t1, t2;
                        for (const auto& r : roster) {
                            const float v = RoleWeightedSplit::HealValue(r.profile_id, r.task_force);
                            const double mmr =
                                MmrService::GetCurrentRating(r.user_id, r.profile_id);
                            if (r.task_force == 1) {
                                t1.heal_score += v; t1.size += 1;
                                t1.class_counts[r.profile_id] += 1; t1.mmr_sum += mmr;
                                t1.class_mmr_sum[r.profile_id] += mmr;
                            } else {
                                t2.heal_score += v; t2.size += 1;
                                t2.class_counts[r.profile_id] += 1; t2.mmr_sum += mmr;
                                t2.class_mmr_sum[r.profile_id] += mmr;
                            }
                        }
                        tf = RoleWeightedSplit::PlaceSingle(selected_profile_id_, t1, t2);
                        break;
                    }
                }
            }
            Logger::Log("tcp",
                "[TcpSession] Continue-in-queue: cache miss for %s on successor=%lld -- policy fallback tf=%d\n",
                session_guid_.c_str(), (long long)successor->instance_id, tf);
        }

        Logger::Log("tcp",
            "[TcpSession] Mission exit: routing %s to successor %lld of parent=%lld queue=%u tf=%d reason=%s\n",
            session_guid_.c_str(), (long long)successor->instance_id,
            (long long)parent_instance_id, parent->queue_id, tf,
            reason ? reason : "unspecified");
        initiate_player_register_for_target(*successor, tf);
        return;
    }

    Logger::Log("tcp",
        "[TcpSession] Mission exit: routing %s to home from parent=%lld reason=%s\n",
        session_guid_.c_str(), (long long)parent_instance_id,
        reason ? reason : "unspecified");
    wait_for_home_map_then_register(120);
}

void TcpSession::initiate_player_register_and_go_play() {
    // Build PLAYER_REGISTER JSON with full character state.
    auto session = PlayerSessionStore::GetByGuid(session_guid_);
    if (!session) {
        Logger::Log("tcp", "[TcpSession] Cannot send PLAYER_REGISTER: session %s not found\n",
            session_guid_.c_str());
        return;
    }

    auto home_instance = InstanceRegistry::GetReadyHomeInstance(site_id_);
    if (!home_instance) {
        Logger::Log("tcp", "[TcpSession] No READY home map instance -- cannot send PLAYER_REGISTER for %s\n",
            session_guid_.c_str());
        return;
    }

    const int task_force =
        ChooseVrHomeTaskForce(*home_instance, selected_profile_id_, session_guid_);
    home_task_force_ = task_force;
    const uint64_t register_token = next_register_token_++;
    active_register_token_ = register_token;

    nlohmann::json reg;
    reg["type"]         = IpcProtocol::MSG_PLAYER_REGISTER;
    reg["session_guid"] = session_guid_;
    reg["register_token"] = register_token;
    reg["profile_id"]   = selected_profile_id_;
    reg["player_name"]  = player_name;
    reg["user_id"]      = user_id_;
    reg["character_id"] = selected_character_id_;
    reg["task_force"]   = task_force;

    // Fetch character for morph_data, head_asm_id, gender_type_value_id
    auto charInfo = PlayerSessionStore::GetCharacterById(selected_character_id_);
    if (charInfo) {
        reg["head_asm_id"]          = charInfo->head_asm_id;
        reg["gender_type_value_id"] = charInfo->gender_type_value_id;
        reg["morph_data"]           = HexUtils::hex_encode(charInfo->morph_data);
    } else {
        reg["head_asm_id"]          = 0;
        reg["gender_type_value_id"] = 0;
        reg["morph_data"]           = "";
    }

    // Embed the character's skill-tree allocation so the game server can apply
    // skill-based effect groups during pawn spawn without a second IPC round-
    // trip. Saves (inbound 0xA0) persist to the same DB, so the next spawn or
    // PLAYER_REGISTER sees fresh rows.
    {
        const int item_profile_id =
            PlayerSessionStore::GetCurrentItemProfile(selected_character_id_);
        this->item_profile_id_ = item_profile_id;
        reg["current_item_profile_id"] = item_profile_id;
        nlohmann::json skillsArr = nlohmann::json::array();
        for (const auto& s : PlayerSessionStore::GetSkillsForCharacter(
                 selected_character_id_, item_profile_id)) {
            nlohmann::json row;
            row["skill_group_id"] = s.skill_group_id;
            row["skill_id"]       = s.skill_id;
            row["points"]         = s.points;
            skillsArr.push_back(row);
        }
        reg["skills"] = skillsArr;
        reg["last_respec_at"] = PlayerSessionStore::GetLastRespecAt(selected_character_id_);
    }

    // Arm 60-second ACK-wait timer.
    auto self(shared_from_this());
    pending_ack_timer_ = std::make_shared<asio::steady_timer>(io_ctx_);
    pending_ack_timer_->expires_after(std::chrono::seconds(60));

    // Register callback for when ACK arrives.
    auto timer = pending_ack_timer_;  // capture by value
    IpcServer::RegisterPendingAck(session_guid_,
        [this, self, timer, home_instance_id = home_instance->instance_id, task_force](
            bool success, int pawn_id) {
            timer->cancel();
            if (success) {
                Logger::Log("tcp", "[TcpSession] PLAYER_REGISTER ACK success for %s pawn_id=%d\n",
                    session_guid_.c_str(), pawn_id);
                // Track player in home map instance
                auto home = InstanceRegistry::GetReadyHomeInstance(site_id_);
                if (home && home->instance_id == home_instance_id) {
                    InstanceRegistry::InsertInstancePlayer(
                        home->instance_id, session_guid_, selected_character_id_, task_force,
                        selected_profile_id_);
                }
                send_go_play_response();
            } else {
                Logger::Log("tcp", "[TcpSession] PLAYER_REGISTER ACK failed for %s\n",
                    session_guid_.c_str());
                // Silent: do not send go_play, do not send error to client
            }
        });

    // Send PLAYER_REGISTER to game instance.
    if (!IpcServer::SendToInstance(home_instance->instance_id, reg.dump())) {
        Logger::Log("tcp", "[TcpSession] No IPC session -- cannot send PLAYER_REGISTER for %s\n",
            session_guid_.c_str());
        pending_ack_timer_->cancel();
        IpcServer::ClearPendingAck(session_guid_);
        pending_ack_timer_.reset();
        return;
    }

    // Timeout handler.
    pending_ack_timer_->async_wait([this, self, timer](std::error_code ec) {
        if (!ec) {
            // Timer expired (60-second timeout). ACK never arrived.
            Logger::Log("tcp", "[TcpSession] PLAYER_REGISTER ACK timeout for %s\n",
                session_guid_.c_str());
            IpcServer::ClearPendingAck(session_guid_);
            // Silent: do not send go_play, do not send error to client
        }
        // ec == operation_aborted means timer was cancelled (ACK arrived or disconnect) -- do nothing
    });
}


void TcpSession::initiate_player_register_for_target(const InstanceInfo& target, int task_force) {
    auto session = PlayerSessionStore::GetByGuid(session_guid_);
    if (!session) {
        Logger::Log("tcp", "[TcpSession] Cannot send PLAYER_REGISTER (target): session %s not found\n",
            session_guid_.c_str());
        return;
    }

    nlohmann::json reg;
    reg["type"]         = IpcProtocol::MSG_PLAYER_REGISTER;
    reg["session_guid"] = session_guid_;
    const uint64_t register_token = next_register_token_++;
    active_register_token_ = register_token;
    reg["register_token"] = register_token;
    reg["profile_id"]   = selected_profile_id_;
    reg["player_name"]  = player_name;
    reg["user_id"]      = user_id_;
    reg["character_id"] = selected_character_id_;
    reg["task_force"]   = task_force;

    auto charInfo = PlayerSessionStore::GetCharacterById(selected_character_id_);
    if (charInfo) {
        reg["head_asm_id"]          = charInfo->head_asm_id;
        reg["gender_type_value_id"] = charInfo->gender_type_value_id;
        reg["morph_data"]           = HexUtils::hex_encode(charInfo->morph_data);
    } else {
        reg["head_asm_id"]          = 0;
        reg["gender_type_value_id"] = 0;
        reg["morph_data"]           = "";
    }

    {
        const int item_profile_id =
            PlayerSessionStore::GetCurrentItemProfile(selected_character_id_);
        this->item_profile_id_ = item_profile_id;
        reg["current_item_profile_id"] = item_profile_id;
        nlohmann::json skillsArr = nlohmann::json::array();
        for (const auto& s : PlayerSessionStore::GetSkillsForCharacter(
                 selected_character_id_, item_profile_id)) {
            nlohmann::json row;
            row["skill_group_id"] = s.skill_group_id;
            row["skill_id"]       = s.skill_id;
            row["points"]         = s.points;
            skillsArr.push_back(row);
        }
        reg["skills"] = skillsArr;
        reg["last_respec_at"] = PlayerSessionStore::GetLastRespecAt(selected_character_id_);
    }

    int64_t target_instance_id = target.instance_id;
    std::string target_map = target.map_name;

    // ACK timer — same 60s budget as the home path.
    auto self(shared_from_this());
    pending_ack_timer_ = std::make_shared<asio::steady_timer>(io_ctx_);
    pending_ack_timer_->expires_after(std::chrono::seconds(60));
    auto timer = pending_ack_timer_;

    IpcServer::RegisterPendingAck(session_guid_,
        [this, self, timer, target_instance_id, target_map, task_force](bool success, int pawn_id) {
            timer->cancel();
            if (success) {
                Logger::Log("tcp", "[TcpSession] PLAYER_REGISTER ACK (target) success for %s instance=%lld pawn_id=%d\n",
                    session_guid_.c_str(), (long long)target_instance_id, pawn_id);
                // Bind player to the successor instance and dispatch GSC_GO_PLAY.
                assigned_instance_id_ = target_instance_id;
                InstanceRegistry::InsertInstancePlayer(
                    target_instance_id, session_guid_, selected_character_id_, task_force,
                    selected_profile_id_);
                auto fresh = InstanceRegistry::GetInstanceById(target_instance_id);
                if (fresh && fresh->state == "READY") {
                    send_go_play_to_instance(*fresh, task_force);
                } else {
                    Logger::Log("tcp", "[TcpSession] Successor instance %lld no longer READY (state=%s) — falling back to home\n",
                        (long long)target_instance_id, fresh ? fresh->state.c_str() : "<missing>");
                    assigned_instance_id_ = 0;
                    wait_for_home_map_then_register(120);
                }
            } else {
                // ACK failure usually means "no seat" (successor full, or game
                // server rejected for some other reason). Fall back to home so
                // the player still ends up somewhere.
                Logger::Log("tcp", "[TcpSession] PLAYER_REGISTER ACK (target) failed for %s instance=%lld — falling back to home\n",
                    session_guid_.c_str(), (long long)target_instance_id);
                assigned_instance_id_ = 0;
                wait_for_home_map_then_register(120);
            }
        });

    if (!IpcServer::SendToInstance(target_instance_id, reg.dump())) {
        Logger::Log("tcp", "[TcpSession] No IPC session for successor %lld — falling back to home for %s\n",
            (long long)target_instance_id, session_guid_.c_str());
        pending_ack_timer_->cancel();
        IpcServer::ClearPendingAck(session_guid_);
        pending_ack_timer_.reset();
        wait_for_home_map_then_register(120);
        return;
    }

    pending_ack_timer_->async_wait([this, self, timer, target_instance_id](std::error_code ec) {
        if (!ec) {
            Logger::Log("tcp", "[TcpSession] PLAYER_REGISTER ACK (target) timeout for %s instance=%lld — falling back to home\n",
                session_guid_.c_str(), (long long)target_instance_id);
            IpcServer::ClearPendingAck(session_guid_);
            wait_for_home_map_then_register(120);
        }
    });
}

bool TcpSession::DeliverSpectateJoin(const std::string& session_guid,
                                     int64_t target_instance_id,
                                     int team_task_force,
                                     std::string& message) {
    auto target = InstanceRegistry::GetInstanceById(target_instance_id);
    if (!target || target->state != "READY" || target->is_home_map) {
        message = "That instance is not available to spectate.";
        return false;
    }

    std::shared_ptr<TcpSession> session;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = g_sessions_.find(session_guid);
        if (it == g_sessions_.end()) {
            message = "Your session was not found.";
            return false;
        }
        session = it->second.lock();
        if (!session) {
            g_sessions_.erase(it);
            message = "Your session was not found.";
            return false;
        }
    }

    session->initiate_player_register_for_spectate(*target, team_task_force);
    message = "Connecting you to instance " + std::to_string(target_instance_id) + " as a spectator"
             + (team_task_force == 1 ? " (attackers)" : team_task_force == 2 ? " (defenders)" : "")
             + "...";
    return true;
}

void TcpSession::initiate_player_register_for_spectate(const InstanceInfo& target,
                                                       int team_task_force) {
    auto session = PlayerSessionStore::GetByGuid(session_guid_);
    if (!session) {
        Logger::Log("tcp", "[TcpSession] Cannot send PLAYER_REGISTER (spectate): session %s not found\n",
            session_guid_.c_str());
        return;
    }

    nlohmann::json reg;
    reg["type"]         = IpcProtocol::MSG_PLAYER_REGISTER;
    reg["session_guid"] = session_guid_;
    const uint64_t register_token = next_register_token_++;
    active_register_token_ = register_token;
    reg["register_token"] = register_token;
    reg["profile_id"]   = selected_profile_id_;
    reg["player_name"]  = player_name;
    reg["user_id"]      = user_id_;
    reg["character_id"] = selected_character_id_;
    // 0/1/2 — purely cosmetic for a spectator (see initiate_player_register_for_spectate
    // doc comment in the header). The DLL never lets this trigger a pawn spawn;
    // is_spectator is what gates that, independent of this value.
    reg["task_force"]   = team_task_force;
    reg["is_spectator"] = true;

    // Head/gender/morph only matter for a spawned pawn's appearance; a
    // spectator never spawns one, but the DLL parses these fields
    // unconditionally, so fill them the same as the normal register path.
    auto charInfo = PlayerSessionStore::GetCharacterById(selected_character_id_);
    if (charInfo) {
        reg["head_asm_id"]          = charInfo->head_asm_id;
        reg["gender_type_value_id"] = charInfo->gender_type_value_id;
        reg["morph_data"]           = HexUtils::hex_encode(charInfo->morph_data);
    } else {
        reg["head_asm_id"]          = 0;
        reg["gender_type_value_id"] = 0;
        reg["morph_data"]           = "";
    }

    int64_t target_instance_id = target.instance_id;

    auto self(shared_from_this());
    pending_ack_timer_ = std::make_shared<asio::steady_timer>(io_ctx_);
    pending_ack_timer_->expires_after(std::chrono::seconds(60));
    auto timer = pending_ack_timer_;

    IpcServer::RegisterPendingAck(session_guid_,
        [this, self, timer, target_instance_id](bool success, int pawn_id) {
            timer->cancel();
            if (success) {
                Logger::Log("tcp", "[TcpSession] PLAYER_REGISTER ACK (spectate) success for %s instance=%lld\n",
                    session_guid_.c_str(), (long long)target_instance_id);
                assigned_instance_id_ = target_instance_id;
                is_spectating_ = true;
                auto fresh = InstanceRegistry::GetInstanceById(target_instance_id);
                if (fresh && fresh->state == "READY") {
                    send_go_play_to_instance(*fresh, 0);
                } else {
                    Logger::Log("tcp", "[TcpSession] Spectate target instance %lld no longer READY (state=%s)\n",
                        (long long)target_instance_id, fresh ? fresh->state.c_str() : "<missing>");
                    assigned_instance_id_ = 0;
                    is_spectating_ = false;
                }
            } else {
                Logger::Log("tcp", "[TcpSession] PLAYER_REGISTER ACK (spectate) failed for %s instance=%lld\n",
                    session_guid_.c_str(), (long long)target_instance_id);
            }
            (void)pawn_id;
        });

    if (!IpcServer::SendToInstance(target_instance_id, reg.dump())) {
        Logger::Log("tcp", "[TcpSession] No IPC session for spectate target %lld for %s\n",
            (long long)target_instance_id, session_guid_.c_str());
        pending_ack_timer_->cancel();
        IpcServer::ClearPendingAck(session_guid_);
        pending_ack_timer_.reset();
        return;
    }

    pending_ack_timer_->async_wait([this, self, timer, target_instance_id](std::error_code ec) {
        if (!ec) {
            Logger::Log("tcp", "[TcpSession] PLAYER_REGISTER ACK (spectate) timeout for %s instance=%lld\n",
                session_guid_.c_str(), (long long)target_instance_id);
            IpcServer::ClearPendingAck(session_guid_);
        }
    });
}

bool TcpSession::DeliverSpectateExit(const std::string& session_guid, std::string& message) {
    std::shared_ptr<TcpSession> session;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = g_sessions_.find(session_guid);
        if (it == g_sessions_.end()) {
            message = "Your session was not found.";
            return false;
        }
        session = it->second.lock();
        if (!session) {
            g_sessions_.erase(it);
            message = "Your session was not found.";
            return false;
        }
    }

    if (!session->is_spectating_) {
        message = "You're not currently spectating.";
        return false;
    }

    Logger::Log("tcp", "[TcpSession] -unspectate: guid=%s leaving instance=%lld\n",
        session_guid.c_str(), (long long)session->assigned_instance_id_);
    session->exit_spectate();
    message = "Leaving spectator mode, returning you to the home map...";
    return true;
}

void TcpSession::exit_spectate() {
    is_spectating_ = false;

    // Same PLAYER_CLOSE primitive as handle_socket_disconnect -- state flip +
    // engine reap of the NetConnection. NOT PLAYER_LEAVE: driving
    // NetConnection__Cleanup on a still-live connection crashes.
    if (assigned_instance_id_ != 0) {
        nlohmann::json close_msg;
        close_msg["type"]           = IpcProtocol::MSG_PLAYER_CLOSE;
        close_msg["session_guid"]   = session_guid_;
        close_msg["register_token"] = active_register_token_;
        const bool ok = IpcServer::SendToInstance(assigned_instance_id_, close_msg.dump());
        Logger::Log("tcp", "[TcpSession] -unspectate: PLAYER_CLOSE guid=%s instance=%lld send=%d\n",
            session_guid_.c_str(), (long long)assigned_instance_id_, (int)ok);
        assigned_instance_id_  = 0;
        active_register_token_ = 0;
    }

    // Straight home -- no route_from_mission_instance, no queue-continuation.
    wait_for_home_map_then_register(120);
}

void TcpSession::RefreshSitePreference() {
    if (user_id_ <= 0) return;
    const std::string stored = Database::GetUserPreference(user_id_, kSitePreferenceKey);
    if (stored.empty()) return;
    const int preferred = std::atoi(stored.c_str());
    if (preferred <= 0) return;

    std::string why;
    const int serving = g_site_config.ResolveSite(preferred, &why);
    if (serving <= 0) return;
    if (serving == site_id_) return;

    Logger::Log("tcp",
        "[TcpSession] region preference %d (stored) -> site %d (%s); session was on %d\n",
        preferred, serving, why.c_str(), site_id_);
    site_id_ = serving;
}

void TcpSession::wait_for_home_map_then_register(int remaining_seconds) {
    if (remaining_seconds <= 0) {
        Logger::Log("tcp", "[TcpSession] Home map instance not ready (timeout): %s\n",
            session_guid_.c_str());
        return;  // Client stays on loading screen; no go_play sent
    }

    // Entering a hub is the point where a region change made earlier takes effect
    // (it may also have been stored while the player was inside an instance).
    RefreshSitePreference();

    // Check for READY home instance first
    auto ready = InstanceRegistry::GetReadyHomeInstance(site_id_);
    if (ready) {
        assigned_instance_id_ = ready->instance_id;
        Logger::Log("tcp", "[TcpSession] Home map ready: instance_id=%lld for %s\n",
            assigned_instance_id_, session_guid_.c_str());
        initiate_player_register_and_go_play();
        return;
    }

    // Check if a home instance is STARTING (someone else triggered it)
    auto home = InstanceRegistry::GetHomeInstance(site_id_);
    if (!home && on_need_home_map_) {
        // No home instance at all — spawn one
        Logger::Log("tcp", "[TcpSession] No home map instance — spawning on demand for %s\n",
            session_guid_.c_str());
        on_need_home_map_();
    }

    // Poll again in 2 seconds
    auto self(shared_from_this());
    auto timer = std::make_shared<asio::steady_timer>(io_ctx_);
    timer->expires_after(std::chrono::seconds(2));
    timer->async_wait([this, self, timer, remaining_seconds](std::error_code ec) {
        if (!ec) {
            wait_for_home_map_then_register(remaining_seconds - 2);
        }
    });
}


void TcpSession::DeliverOpenWorldTravel(const std::string& session_guid,
                                        const std::string& map_name,
                                        int task_force) {
    std::shared_ptr<TcpSession> session;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = g_sessions_.find(session_guid);
        if (it == g_sessions_.end()) {
            Logger::Log("travel", "[TcpSession] DeliverOpenWorldTravel: no session for guid=%s\n",
                session_guid.c_str());
            return;
        }
        session = it->second.lock();
        if (!session) {
            g_sessions_.erase(it);
            Logger::Log("travel", "[TcpSession] DeliverOpenWorldTravel: expired session guid=%s\n",
                session_guid.c_str());
            return;
        }
    }

    if (session->travel_in_flight_) {
        Logger::Log("travel",
            "[TcpSession] DeliverOpenWorldTravel: guid=%s already travelling — ignoring repeat\n",
            session_guid.c_str());
        return;
    }
    session->travel_in_flight_ = true;
    Logger::Log("travel", "[TcpSession] Travel requested: guid=%s → '%s' tf=%d\n",
        session_guid.c_str(), map_name.c_str(), task_force);
    session->travel_to_map_when_ready(map_name, task_force, 120);
}

void TcpSession::travel_to_map_when_ready(const std::string& map_name, int task_force,
                                          int remaining_seconds) {
    if (remaining_seconds <= 0) {
        Logger::Log("travel",
            "[TcpSession] Travel to '%s' timed out for %s — staying put\n",
            map_name.c_str(), session_guid_.c_str());
        travel_in_flight_ = false;
        return;
    }

    auto ready = InstanceRegistry::GetReadyInstance(map_name);
    if (ready) {
        if (assigned_instance_id_ == ready->instance_id) {
            Logger::Log("travel", "[TcpSession] %s is already on '%s' (instance=%lld)\n",
                session_guid_.c_str(), map_name.c_str(), (long long)ready->instance_id);
            travel_in_flight_ = false;
            return;
        }
        if (assigned_instance_id_ != 0) {
            InstanceRegistry::MarkInstancePlayerLeft(assigned_instance_id_, session_guid_);
        }
        Logger::Log("travel", "[TcpSession] Travelling %s from instance=%lld to '%s' instance=%lld tf=%d\n",
            session_guid_.c_str(), (long long)assigned_instance_id_, map_name.c_str(),
            (long long)ready->instance_id, task_force);
        travel_in_flight_ = false;
        initiate_player_register_for_target(*ready, task_force);
        return;
    }

    // Still STARTING (or the spawn hasn't inserted its row yet) — poll.
    auto self(shared_from_this());
    auto timer = std::make_shared<asio::steady_timer>(io_ctx_);
    timer->expires_after(std::chrono::seconds(2));
    timer->async_wait([this, self, timer, map_name, task_force, remaining_seconds](std::error_code ec) {
        if (!ec) {
            travel_to_map_when_ready(map_name, task_force, remaining_seconds - 2);
        } else {
            travel_in_flight_ = false;
        }
    });
}

void TcpSession::handle_packet(const uint8_t* data, size_t length) {
	if (length < 6) {
		Logger::Log("tcp", "[%s] Packet too short\n", Logger::GetTime());
		return;
	}

	const uint8_t* p = data + 2;
	uint16_t packet_type = p[0] | (p[1] << 8);
	uint16_t item_count  = p[2] | (p[3] << 8);

	switch (packet_type) {
		case GA_U::GSC_USER_LOGIN: {
			std::error_code endpoint_ec;
			auto remote_endpoint = socket_.remote_endpoint(endpoint_ec);
			std::string remote_ip_str;
			if (!endpoint_ec) {
				auto remote_ip = remote_endpoint.address();
				remote_ip_str = remote_ip.to_string();
				ip_address_ = remote_ip_str + ":" + std::to_string(remote_endpoint.port());
				// skal - NAT support:
				//		detect if the remote ip is part of one of our local networks
				//		obv. done only if we do have some local networks defined and the address is IPv4 (it should be though since IPv6 is not supported)
				if (host_.empty() && !s_nat_info_list.empty() && remote_ip.is_v4()) {
					const asio::ip::address_v4 remote_ip4 = remote_ip.to_v4();
					for (const net_info_t& net : s_nat_info_list) {
						if (net.ip_range.find(remote_ip4) != net.ip_range.end()) {
							host_ = net.srv_ip.to_string();
							Logger::Log("tcp", "client %s is in one of our local networks, will serve the NAT address: %s\n", remote_ip_str.c_str(), host_.c_str());
							break;
						}
					}
				}
			} else {
				ip_address_ = "<unknown>";
			}

			// skal - NAT support: fallback to public server address in any other situation (not local net match or no local nets at all)
			if (host_.empty()) {
				host_ = s_host_;
				Logger::Log("tcp", "client %s is NOT in one of our local networks, will server the public address: %s\n", remote_ip_str.c_str(), host_.c_str());
			}

			if (IsLoginIpCoolingDown(remote_ip_str)) {
				Logger::Log("tcp",
					"[%s] GSC_USER_LOGIN ignored during failed-login cooldown ip=%s\n",
					Logger::GetTime(), remote_ip_str.c_str());
				break;
			}

			// IP ban check — runs BEFORE username parsing so banned-by-IP
			// sources don't even get the transient pre-login response.
			if (auto ip_ban = Database::FindActiveBanForIp(remote_ip_str)) {
				Database::InsertSession(0, /*username yet unknown*/"", remote_ip_str, "banned");
				Logger::Log("ban", "[ban] ip-match ip=%s reason=\"%s\" mode=%s\n",
					remote_ip_str.c_str(), ip_ban->reason.c_str(), s_ban_spoof_mode_.c_str());
				ApplyBanSpoof();
				break;
			}

			PacketView pkt(data + 6, length - 6);

			// The client's region choice. Read here, but resolved against the
			// account's stored preference once the user is known (below).
			int requested_site_id = 0;
			{
				auto site_field = pkt.Read4B(GA_T::SYS_SITE_ID);
				requested_site_id = site_field ? static_cast<int>(*site_field) : 0;
			}

			auto read_login_name = [&pkt](uint16_t type) -> std::string {
				auto field = pkt.ReadString(type);
				return field ? TrimAsciiWhitespace(*field) : std::string();
			};
			std::string requested_user_name = read_login_name(GA_T::USER_NAME);
			const char* login_field_name = "USER_NAME";
			if (requested_user_name.empty()) {
				requested_user_name = read_login_name(GA_T::PLAYER_NAME);
				login_field_name = "PLAYER_NAME";
			}
			if (requested_user_name.empty()) {
				requested_user_name = read_login_name(GA_T::DATABASE_LOGIN);
				login_field_name = "DATABASE_LOGIN";
			}
			if (requested_user_name.empty()) {
				requested_user_name = read_login_name(GA_T::HOST_LOGIN);
				login_field_name = "HOST_LOGIN";
			}
			if (requested_user_name.empty()) {
				requested_user_name = read_login_name(GA_T::HOST_SQL_LOGIN);
				login_field_name = "HOST_SQL_LOGIN";
			}
			const bool has_user_name = !requested_user_name.empty();

			if (!has_user_name) {
				Logger::Log("tcp",
					"[%s] GSC_USER_LOGIN pre-login frame with no account fields; transient response only ip=%s item_count=%u len=%zu\n",
					Logger::GetTime(), ip_address_.c_str(), item_count, length);
				// Remember the issued nonce: the client encrypts its credential
				// blob against it, and the next (credentialed) frame on this
				// connection verifies against it.
				pending_login_challenge_guid_ = GenerateSessionGuid();
				send_login_response_for("", pending_login_challenge_guid_);
				break;
			}
			if (EqualsIgnoreAsciiCase(requested_user_name, "unknown")) {
				Logger::Log("tcp",
					"[%s] GSC_USER_LOGIN reserved username rejected ip=%s\n",
					Logger::GetTime(), ip_address_.c_str());
				Database::InsertSession(0, requested_user_name, remote_ip_str, "rejected");
				MarkFailedLoginIp(remote_ip_str);
				close_after_login_rejection();
				break;
			}
			if (!IsPrintableAsciiUsername(requested_user_name)) {
				std::string hex_dump;
				hex_dump.reserve(requested_user_name.size() * 2);
				static const char kHex[] = "0123456789ABCDEF";
				for (unsigned char c : requested_user_name) {
					hex_dump.push_back(kHex[c >> 4]);
					hex_dump.push_back(kHex[c & 0x0F]);
				}
				Logger::Log("tcp",
					"[%s] GSC_USER_LOGIN invalid characters in account name rejected ip=%s hex=%s\n",
					Logger::GetTime(), ip_address_.c_str(), hex_dump.c_str());
				Database::InsertSession(0, requested_user_name, remote_ip_str, "rejected");
				MarkFailedLoginIp(remote_ip_str);
				send_login_rejected_response("Invalid characters in account name.");
				close_after_login_rejection();
				break;
			}

			if (!session_guid_.empty()) {
				Logger::Log("tcp",
					"[%s] GSC_USER_LOGIN replacing prior session guid=%s name=%s\n",
					Logger::GetTime(), session_guid_.c_str(), player_name.c_str());
				if (session_row_id_) {
					Database::FinalizeSession(session_row_id_);
					session_row_id_ = 0;
				}
				MatchmakingService::RemovePlayer(session_guid_);
				// Same-socket relogin means the player went back to the login
				// screen voluntarily — leave the team, don't park offline.
				TeamService::HandleVoluntaryExit(session_guid_);
				UnregisterSession(session_guid_);
				IpcServer::ClearPendingAck(session_guid_);
				PlayerSessionStore::Unregister(session_guid_);
				session_guid_.clear();
				user_id_ = 0;
				selected_character_id_ = 0;
				selected_profile_id_ = 0;
				item_profile_id_ = 0;
				assigned_instance_id_ = 0;
				current_match_queue_id_ = 0;
				pending_match_instance_id_ = 0;
				pending_match_game_mode_.clear();
				pending_match_task_force_ = 1;
			}

			// NB: a login colliding with an existing session is no longer
			// rejected here — it evicts the stale session AFTER password
			// verification below (re-login takeover). Rejecting pre-verify
			// locked crashed players out until keepalive reaped the dead
			// socket — and forever when a hung client kept ACKing probes.

			// ---- Password verification (challenge-response) -------------------
			// The client encrypted a credential blob against the SESSION_GUID
			// nonce we issued in the pre-login frame. Recover the per-account
			// verifier (SHA256 of the RC4 keystream) and compare. A brand-new
			// account — or a legacy account with no verifier yet — registers it
			// (trust-on-first-use). See
			// .planning/2026-06-08-password-verification-design.md.
			bool store_new_verifier = false;
			std::vector<uint8_t> new_verifier;
			if (s_require_password_verification_ &&
			    (login_field_name == std::string("USER_NAME") ||
			     login_field_name == std::string("PLAYER_NAME"))) {
				const std::string challenge = pending_login_challenge_guid_;
				pending_login_challenge_guid_.clear();  // one-shot: no replay

				// DYNAMIC_UINT32_SIZE fields come back with a 4B length prefix;
				// strip it to get the raw RC4 ciphertext (same as the DWORDS
				// morph-blob handler in ADD_PLAYER_CHARACTER).
				auto blobRaw = pkt.ReadNBytes(GA_T::BIN_BLOB);
				std::vector<uint8_t> blob;
				if (blobRaw && blobRaw->size() > 4)
					blob.assign(blobRaw->begin() + 4, blobRaw->end());

				std::vector<uint8_t> computed;
				if (!blob.empty() && !challenge.empty())
					computed = LoginAuth::ComputeVerifier(challenge, requested_user_name, blob);

				PlayerSessionStore::UserAuth auth =
					PlayerSessionStore::GetUserAuth(requested_user_name);

				if (auth.exists && !auth.verifier.empty()) {
					// Registered account — the blob MUST verify.
					if (computed.empty() || computed != auth.verifier) {
						Logger::Log("tcp",
							"[%s] GSC_USER_LOGIN incorrect password name=%s ip=%s blob=%s challenge=%s\n",
							Logger::GetTime(), requested_user_name.c_str(), ip_address_.c_str(),
							blob.empty() ? "missing" : "present", challenge.empty() ? "missing" : "present");
						Database::InsertSession(auth.user_id, requested_user_name, remote_ip_str, "rejected");
						// Unlike bans (which stay silent so the player just sees a
						// hang), a wrong password gets a real error the client can
						// display. 18760 = the client's "incorrect password" msg id.
						//
						// Do NOT close the socket here and do NOT trip the failed-
						// login IP cooldown: closing immediately after the write
						// races the response into a TCP RST (the client never parses
						// it → spinner hangs), and the cooldown would block the
						// retry. Leaving the connection open lets the client show
						// the error and re-attempt on the same socket, exactly like
						// the normal success response path.
						send_login_rejected_response("Incorrect password.", 18760);
						break;
					}
				} else if (!computed.empty()) {
					// New account, or legacy row with no verifier — capture it.
					store_new_verifier = true;
					new_verifier = std::move(computed);
				}
				// else: new/legacy account with no usable blob (non-standard
				// login path) — allow through; there is nothing to verify yet.
			}

			player_name = requested_user_name;
			const int64_t resolved_user_id = PlayerSessionStore::UpsertUser(player_name);

			if (store_new_verifier) {
				PlayerSessionStore::SetUserVerifier(resolved_user_id, new_verifier,
				                                    (int64_t)std::time(nullptr));
				Logger::Log("tcp",
					"[%s] GSC_USER_LOGIN registered password verifier name=%s user_id=%lld\n",
					Logger::GetTime(), player_name.c_str(), (long long)resolved_user_id);
			}

			// Account ban check — runs after username validation/dedup so a
			// banned user typing a different name doesn't accidentally match.
			if (auto user_ban = Database::FindActiveBanForUser(resolved_user_id)) {
				Database::InsertSession(resolved_user_id, player_name, remote_ip_str, "banned");
				Logger::Log("ban", "[ban] user-match user_id=%lld name=%s ip=%s reason=\"%s\" mode=%s\n",
					(long long)resolved_user_id, player_name.c_str(), remote_ip_str.c_str(),
					user_ban->reason.c_str(), s_ban_spoof_mode_.c_str());
				ApplyBanSpoof();
				break;
			}

			// Re-login takeover: this login passed verification, so it owns
			// the account — evict any session still registered under the same
			// name (crashed or hung client whose socket wasn't reaped yet)
			// instead of rejecting. Loop in case multiple stale rows exist;
			// EvictStaleSession always removes the store row, so it converges.
			if (!s_allow_duplicate_account_logins_) {
				while (auto existing = PlayerSessionStore::GetByPlayerName(player_name)) {
					Logger::Log("tcp",
						"[%s] GSC_USER_LOGIN takeover name=%s stale_guid=%s stale_ip=%s new_ip=%s\n",
						Logger::GetTime(), player_name.c_str(),
						existing->session_guid.c_str(), existing->ip_address.c_str(),
						ip_address_.c_str());
					EvictStaleSession(existing->session_guid, "re-login takeover");
				}
			}

			session_guid_ = GenerateSessionGuid();
			RegisterSession(session_guid_, shared_from_this());
			user_id_ = resolved_user_id;
			session_row_id_   = Database::InsertSession(user_id_, player_name, remote_ip_str, "ok");

			// Region: explicit choice at this login wins, then the account's stored
			// preference, then the config default. What we actually serve is written
			// back, so the stored value is always something we can place on.
			{
				const std::string stored = Database::GetUserPreference(user_id_, kSitePreferenceKey);
				const int stored_site = stored.empty() ? 0 : std::atoi(stored.c_str());
				const int preferred = requested_site_id > 0 ? requested_site_id : stored_site;
				std::string why;
				site_id_ = g_site_config.ResolveSite(preferred, &why);
				Logger::Log("tcp",
					"[TcpSession] login region: requested=%d stored=%d -> serving site %d (%s)\n",
					requested_site_id, stored_site, site_id_, why.c_str());
				if (stored_site != site_id_) {
					Database::SetUserPreference(user_id_, kSitePreferenceKey,
						std::to_string(site_id_));
				}
			}
			session_login_at_ = (int64_t)std::time(nullptr);

			// Strip any inventory rows / equip references for items the
			// operator has marked as crash-on-equip in ga_item_blacklist.
			// Runs before send_login_response so the client never sees the
			// bad item in any subsequent SEND_INVENTORY / character data.
			PlayerSessionStore::PurgeBlacklistedItems(user_id_);

			{
				SessionInfo info;
				info.session_guid = session_guid_;
				info.player_name = player_name;
				info.ip_address = ip_address_;
				info.user_id = user_id_;
				PlayerSessionStore::Register(info);
			}

			Logger::Log("tcp", "[%s] Received: GSC_USER_LOGIN [0x%04X], name: %s field=%s guid: %s ip: %s\n",
			   Logger::GetTime(), packet_type, player_name.c_str(), login_field_name, session_guid_.c_str(), ip_address_.c_str());

			// Preemptively ensure a home map instance is starting so it's
			// likely READY by the time the player selects a character.
			EnsureHomeMapWarm("login pre-spawn");

			send_login_response();
			break;
		}
		case GA_U::GSC_CHARACTER_LIST:
			Logger::Log("tcp", "[%s] Received: GSC_CHARACTER_LIST [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			send_character_list_response();
			// send_character_list_queue_response();
			break;
		case GA_U::PLAYER_UPDATE_CLIENT: {
			Logger::Log("tcp", "[%s] Received: PLAYER_UPDATE_CLIENT [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);

			// The client sends this when the player picks a different region in the
			// UI. The body is optional as far as we know -- we never parsed it before
			// -- so treat a missing field as "no change" and log what actually
			// arrived, which is also the evidence for how the client uses these ids.
			{
				PacketView pkt(data + 6, length - 6);
				auto site_field = pkt.Read4B(GA_T::SYS_SITE_ID);
				if (site_field) {
					const int requested = static_cast<int>(*site_field);
					std::string why;
					const int serving = g_site_config.ResolveSite(requested, &why);
					Logger::Log("tcp",
						"[TcpSession] PLAYER_UPDATE_CLIENT region: requested=%d -> %d (%s); "
						"current session site=%d, placed=%d\n",
						requested, serving, why.c_str(), site_id_,
						(int)(assigned_instance_id_ != 0));
					if (user_id_ > 0 && serving > 0) {
						Database::SetUserPreference(user_id_, kSitePreferenceKey,
							std::to_string(serving));
					}
					// Adopt it into the live session straight away: the matchmaker
					// places the next match from this field (PreferredSitesOf), so
					// holding the old value until the next login would keep sending
					// the player to the region they just left. The hub he is sitting
					// in stays as it is; RefreshSitePreference() re-derives this from
					// the stored preference whenever he (re)enters a hub.
					if (serving > 0) site_id_ = serving;
				} else {
					Logger::Log("tcp",
						"[TcpSession] PLAYER_UPDATE_CLIENT carried no SYS_SITE_ID\n");
				}
			}

			send_player_update_client_response();
			break;
		}
		case GA_U::GET_LOOT_TABLE_ITEMS_BY_ID_FILTERED:
			Logger::Log("tcp", "[%s] Received: GET_LOOT_TABLE_ITEMS_BY_ID_FILTERED [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			send_get_loot_table_items_by_id_filtered_response();
			break;
		case GA_U::RELAY_LOG: {
			// Phase 10: IPC GAME_EVENT will populate event queues here.
			// For now, RELAY_LOG is a keepalive -- no action needed.
			break;
		}
		case GA_U::GSC_SELECT_CHARACTER: {
			PacketView pkt(data + 6, length - 6);
			int64_t nCharacterId = pkt.Read4B(GA_T::CHARACTER_ID).value_or(0);

			Logger::Log("tcp", "[%s] Received: GSC_SELECT_CHARACTER [0x%04X] charId=%lld session_guid=%s\n",
				Logger::GetTime(), packet_type, nCharacterId, session_guid_.c_str());

			LogData(data, length);

			// Look up the requested character from DB and select it.
			if (nCharacterId != 0) {
				auto charInfo = PlayerSessionStore::GetCharacterById(nCharacterId);
				if (charInfo && charInfo->user_id == user_id_ && charInfo->deleted_at == 0) {
					selected_character_id_ = charInfo->id;
					selected_profile_id_   = charInfo->profile_id;
					PlayerSessionStore::SetSelectedCharacter(session_guid_, charInfo->id, charInfo->profile_id);
					// Picked into a live community event? Put them back in their team.
					EventService::OnPlayerSelected(user_id_);
					// Top up this user's account-scoped inventory pool from
					// ClassLoadouts.cpp. Idempotent — existing inventory rows
					// keep their stable `inventory_id`. Gameplay devices stay
					// bag-only until the player equips them; stable IDs make the
					// equip screen safe between sessions.
					PlayerSessionStore::SeedInventoryFromLoadouts(charInfo->user_id);
					// HUMAN BASE ATTRIBUTES (slot 14) is server-pinned — the
					// player can't equip it via the UI, so the row must exist
					// in ga_character_devices before SEND_INVENTORY ships or
					// the client hits the resubmit loop on the REST device.
					// INSERT OR IGNORE per loadout profile — defensive against
					// existing characters whose slot 14 was never written.
					PlayerSessionStore::PinClassDeviceSlot14(selected_character_id_);
					Logger::Log("tcp", "[%s] GSC_SELECT_CHARACTER: selected charId=%lld profile=%u\n",
						Logger::GetTime(), selected_character_id_, selected_profile_id_);
				} else {
					Logger::Log("tcp", "[%s] GSC_SELECT_CHARACTER: charId=%lld not found or wrong user (user_id_=%lld)\n",
						Logger::GetTime(), nCharacterId, user_id_);
				}
			}

			send_select_character_response();

			// Wait for a READY home map instance, then send PLAYER_REGISTER.
			wait_for_home_map_then_register(120);  // 120 second timeout

			break;
		}
		case GA_U::PLAYER_LOGOFF:
			Logger::Log("tcp", "[%s] Received: PLAYER_LOGOFF [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			// Quitting the game is a voluntary exit — leave the team now
			// instead of lingering as an offline member.
			if (!session_guid_.empty())
				TeamService::HandleVoluntaryExit(session_guid_);
			break;
		case GA_U::PLAYER_LEAVE_GAME: {
			// Client sends this when the user clicks "Disconnect" in the in-game
			// menu — TCP stays alive but the player goes back to character select.
			// We must tell the game-DLL instance to tear down the UDP UNetConnection,
			// PlayerController and Pawn for this session_guid right now. Without
			// this the stale connection lingers in NetDriver->ClientConnections
			// until the engine's ConnectionTimeout (~30s), so picking a character
			// again routes the new HELLO into the stale USOCK_Open connection
			// and the client times out back to the login screen.
			Logger::Log("tcp", "[%s] Received: PLAYER_LEAVE_GAME [0x%04X] guid=%s instance=%lld\n",
				Logger::GetTime(), packet_type, session_guid_.c_str(), (long long)assigned_instance_id_);

			// Disconnect button = voluntary exit → leave the team (a socket
			// drop keeps offline-marked membership instead).
			if (!session_guid_.empty())
				TeamService::HandleVoluntaryExit(session_guid_);

			if (assigned_instance_id_ != 0 && !session_guid_.empty()) {
				nlohmann::json leave;
				leave["type"]         = IpcProtocol::MSG_PLAYER_LEAVE;
				leave["session_guid"] = session_guid_;
				leave["register_token"] = active_register_token_;
				bool ok = IpcServer::SendToInstance(assigned_instance_id_, leave.dump());
				Logger::Log("tcp", "[TcpSession] PLAYER_LEAVE dispatched guid=%s instance=%lld token=%llu send=%d\n",
					session_guid_.c_str(), (long long)assigned_instance_id_,
					(unsigned long long)active_register_token_, (int)ok);
			}

			// Drop the instance assignment so a subsequent SELECT_CHARACTER goes
			// through wait_for_home_map_then_register again from a clean slate.
			assigned_instance_id_      = 0;
			active_register_token_     = 0;
			pending_match_instance_id_ = 0;
			pending_match_game_mode_.clear();
			break;
		}
		case GA_U::GSC_CHANGE_INSTANCE: {
			// Sent when the player clicks "End Mission" on the post-match
			// screen OR opens the in-mission escape menu and chooses Exit.
			// Same packet, two scenarios — distinguished by whether the
			// parent's BeginEndMission has fired (end_mission_at IS NOT NULL).
			//
			// Decision matrix:
			//   parent.end_mission_at IS NULL    → in-mission exit, always home
			//   ... NOT NULL, queue.continue=0   → end-mission button, home (vanilla)
			//   ... NOT NULL, queue.continue=1   → end-mission button, try successor
			//                                       — if no successor or full → home fallback
			PacketView pkt(data + 6, length - 6);
			uint32_t targetMapGameId  = pkt.Read4B(GA_T::MAP_GAME_ID).value_or(0);
			uint32_t targetInstanceId = pkt.Read4B(GA_T::MAP_INSTANCE_ID).value_or(0);

			Logger::Log("tcp", "[%s] Received: GSC_CHANGE_INSTANCE [0x%04X] guid=%s mapGameId=%u instanceId=%u (from=%lld)\n",
				Logger::GetTime(), packet_type, session_guid_.c_str(),
				targetMapGameId, targetInstanceId, (long long)assigned_instance_id_);

			if (targetMapGameId != 0 || targetInstanceId != 0) {
				Logger::Log("tcp", "[TcpSession] GSC_CHANGE_INSTANCE: targeted switch not implemented (mapGameId=%u instanceId=%u) — ignoring\n",
					targetMapGameId, targetInstanceId);
				break;
			}

			// Snapshot the parent before we tear down the seat — we need
			// its end_mission_at + queue_id to decide where to route.
			int64_t parent_instance_id = assigned_instance_id_;
			std::optional<InstanceInfo> parent;
			if (parent_instance_id != 0) {
				parent = InstanceRegistry::GetInstanceById(parent_instance_id);
			}
			if (parent && parent->is_home_map && parent->state == "READY") {
				pending_match_instance_id_ = 0;
				pending_match_game_mode_.clear();

				if (parent->map_name == "Dome3_VR_Arena_P") {
					nlohmann::json action;
					action["type"] = IpcProtocol::MSG_PLAYER_ACTION;
					action["session_guid"] = session_guid_;
					action["action"] = "return_home_area";

					bool ok = IpcServer::SendToInstance(parent_instance_id, action.dump());
					Logger::Log("tcp",
						"[TcpSession] GSC_CHANGE_INSTANCE: same-home VR return action instance=%lld send=%d for %s\n",
						(long long)parent_instance_id, (int)ok, session_guid_.c_str());
					break;
				}

				Logger::Log("tcp",
					"[TcpSession] GSC_CHANGE_INSTANCE: home map %s has no same-home return handler; keeping connection for %s\n",
					parent->map_name.c_str(), session_guid_.c_str());
				break;
			}

			// NB: do NOT send MSG_PLAYER_LEAVE here, even though that would
			// tear the mission-side connection down immediately. PLAYER_LEAVE
			// → NetConnection__Cleanup → engine UNetConnection::Cleanup
			// crashes mid-mission with a null deref at GlobalAgenda.exe+0x4283,
			// because the connection is still fully live (live PlayerController,
			// Pawn, channel array, AI/objective references). The Disconnect
			// path doesn't crash because the client tears down its UDP socket
			// first so the engine has already quiesced the connection by the
			// time we ask it to clean up.
			//
			// We still mark the control-server roster row left before routing,
			// so empty mission instances can be stopped without waiting for
			// the old NetConnection timeout. We just avoid calling the unsafe
			// in-engine cleanup path on a live connection.
			//
			// TODO(crash-debug): find what's null inside CallOriginal at
			// NetConnection__Cleanup.cpp:84 when called on a live connection,
			// then re-enable an immediate teardown here.
			route_from_mission_instance(parent_instance_id, "client change-instance");
			break;
		}
		case GA_U::ADD_PLAYER_CHARACTER: {
			Logger::Log("tcp", "[%s] Received: ADD_PLAYER_CHARACTER [0x%04X]\n", Logger::GetTime(), packet_type);
			// Field set confirmed from a live capture: PROFILE_ID, HEAD_ASM_ID,
			// HAIR_ASM_ID, GENDER_TYPE_VALUE_ID, DWORDS (morph blob), CALLER_ID.
			// The client sends no SKIN/EYE_MATERIAL_PARAMETER_ID — skin tone is
			// carried inside the morph blob, so those two columns stay 0.
			PacketView pkt(data + 6, length - 6);
			// uint32_t trainingMapGameId  = pkt.Read4B(GA_T::TRAINING_MAP_GAME_ID).value_or(0);  // unused: both paths now use initiate_player_register_and_go_play
			pkt.Read4B(GA_T::TRAINING_MAP_GAME_ID);  // consume but ignore
			uint32_t profileId          = pkt.Read4B(GA_T::PROFILE_ID).value_or(GA_G::PROFILE_ID_ASSAULT);
			uint32_t headAsmId          = pkt.Read4B(GA_T::HEAD_ASM_ID).value_or(1605);
			uint32_t genderTypeId       = pkt.Read4B(GA_T::GENDER_TYPE_VALUE_ID).value_or(853);
			// CharacterInfoStruct also carries hair / skin / eye selections
			// from the head menu (TgDataInterface.uc + TgLoginHUD.uc:128).
			// Previously discarded → server hardcoded HAIR_ASM_ID=0x85D in
			// the character-list response, which is incompatible with most
			// non-default heads and crashes the client during pawn-asm
			// attach. Persist what the player actually picked.
			// 1974 = NewHair15 (asm_mesh_type_value_id=850, the in-game
			// pawn hair category) — same asm SpawnBotPawn sets on bots.
			// Asm 0 doesn't exist; asm 403 PC_CHARBUILD_Bald is in the
			// character-builder UI category (type 596) and isn't
			// loadable from the in-game pawn-attach pipeline — both
			// crash the client at 0x109d1f5b.
			uint32_t hairAsmId          = pkt.Read4B(GA_T::HAIR_ASM_ID).value_or(1974);
			uint32_t skinMatParamId     = pkt.Read4B(GA_T::SKIN_MATERIAL_PARAMETER_ID).value_or(0);
			uint32_t eyeMatParamId      = pkt.Read4B(GA_T::EYE_MATERIAL_PARAMETER_ID).value_or(0);

			// DWORDS payload: 4B length prefix + raw morph bytes — strip prefix before storing.
			std::vector<uint8_t> morphBlob;
			auto dwordsRaw = pkt.ReadNBytes(GA_T::DWORDS);
			if (dwordsRaw && dwordsRaw->size() > 4)
				morphBlob.assign(dwordsRaw->begin() + 4, dwordsRaw->end());

			selected_character_id_ = PlayerSessionStore::InsertCharacter(
				user_id_, profileId, headAsmId, genderTypeId, morphBlob,
				hairAsmId, skinMatParamId, eyeMatParamId);
			if (selected_character_id_ == 0) {
				selected_profile_id_ = 0;
				Logger::Log("tcp", "[%s] ADD_PLAYER_CHARACTER failed: profile=%u user=%lld -- not registering player\n",
					Logger::GetTime(), profileId, (long long)user_id_);
				break;
			}
			selected_profile_id_   = profileId;
			PlayerSessionStore::SetSelectedCharacter(session_guid_, selected_character_id_, selected_profile_id_);

			Logger::Log("tcp", "[%s] ADD_PLAYER_CHARACTER: profile=%u head=%u gender=%u hair=%u skin=%u eye=%u morphBytes=%u charId=%lld\n",
				Logger::GetTime(), profileId, headAsmId, genderTypeId,
				hairAsmId, skinMatParamId, eyeMatParamId,
				(unsigned)morphBlob.size(), selected_character_id_);

			send_add_player_character_response();
			// Pair the ADD with an implicit SELECT so the client opens its
			// chat connection. CGameClient__HandleSelectCharacterResponseInternal
			// is the only response handler in the binary that reads CHAT_NET_ADDR
			// and sends the SESSION_GUID handshake — without this, new-player
			// chat sockets never open. selected_character_id_/profile_id_ are
			// already set from InsertCharacter above, so the response auto-
			// targets the freshly-created character.
			send_select_character_response();
			// Both tutorial and normal paths use wait-for-READY then PLAYER_REGISTER flow.
			wait_for_home_map_then_register(120);  // 120 second timeout
			break;
		}
		case GA_U::DELETE_CHARACTER: {
			PacketView pkt(data + 6, length - 6);
			int64_t nCharacterId = pkt.Read4B(GA_T::CHARACTER_ID).value_or(0);
			Logger::Log("tcp", "[%s] Received: DELETE_CHARACTER [0x%04X] charId=%lld user=%lld\n",
				Logger::GetTime(), packet_type, (long long)nCharacterId, (long long)user_id_);

			bool deleted = nCharacterId != 0 &&
				PlayerSessionStore::SoftDeleteCharacter(nCharacterId, user_id_);
			if (!deleted)
				Logger::Log("tcp", "[%s] DELETE_CHARACTER: charId=%lld not deleted (not found, wrong user, or already deleted)\n",
					Logger::GetTime(), (long long)nCharacterId);

			// Push a fresh GSC_CHARACTER_LIST either way — the character-select
			// scene's UpdateCharacterListCallback rebuilds the roster from it,
			// which both removes the deleted entry and leaves the
			// CSS_DELETING_CHARACTER wait state.
			send_character_list_response();
			break;
		}
		case GA_U::UPDATE_NEW_MAIL_COUNT:
			Logger::Log("tcp", "[%s] Received: UPDATE_NEW_MAIL_COUNT [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			send_update_new_mail_count_response();
			break;
		case GA_U::GET_TICKET_INFO:
			Logger::Log("tcp", "[%s] Received: GET_TICKET_INFO [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			send_get_ticket_info_response();
			break;
		case GA_U::MATCH_JOIN: {
			Logger::Log("tcp", "[%s] Received: MATCH_JOIN [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			PacketView pkt(data + 6, length - 6);
			uint32_t matchQueueId = pkt.Read4B(GA_T::MATCH_QUEUE_ID).value_or(0);
			uint32_t matchFilters = pkt.Read4B(GA_T::MATCH_FILTERS).value_or(0);

			// Teamed: only the leader manages the queue, and joining queues the
			// WHOLE team as one party.
			if (TeamService::IsTeamed(session_guid_)) {
				if (!TeamService::IsLeader(session_guid_)) {
					send_team_system_message(TeamService::MSG_QUEUE_LEADER_ONLY, "");
					break;
				}
				auto party = TeamService::BuildParty(session_guid_);
				if (!party) break;
				auto cfg = MatchmakingService::GetQueueConfig(matchQueueId);
				// DLC gate: the queue list already hides fully-locked queues,
				// but a crafted MATCH_JOIN must not bypass it. A team needs a
				// COMMON map — some pool map every member owns — else no pop
				// could ever seat the whole party (parties are atomic).
				if (cfg) {
					std::vector<std::vector<int64_t>> member_sets;
					for (const auto& member : party->members)
						member_sets.push_back(Database::GetInstalledDlcIds(member.user_id));
					bool locked = !cfg->map_pool.empty();
					for (const auto& e : cfg->map_pool) {
						bool all_own = true;
						for (const auto& set : member_sets)
							if (!mm::EntryPlayableWith(e, set)) { all_own = false; break; }
						if (all_own) { locked = false; break; }
					}
					if (locked) {
						Logger::Log("tcp", "[TcpSession] MATCH_JOIN: queue %u DLC-locked for team of %s\n",
							matchQueueId, session_guid_.c_str());
						ChatSession::SystemMessageToGuid(session_guid_,
							"*** Cannot queue: this queue needs DLC maps that you or a teammate don't have installed (see the launcher's DLC section). ***");
						break;
					}
				}
				if (cfg && cfg->team_policy == TeamPolicy::Block) {
					Logger::Log("tcp", "[TcpSession] MATCH_JOIN: queue %u blocks teams — leader %s\n",
						matchQueueId, session_guid_.c_str());
					break;
				}
				if (cfg && party->size() > mm::MaxTeamSize(*cfg)) {
					send_team_system_message(TeamService::MSG_TEAM_TOO_LARGE, "");
					break;
				}
				if (EventService::IsMixedEventParty(matchQueueId, *party)) {
					ChatSession::SystemMessageToGuid(session_guid_,
						"*** Event team: everyone in your team must be on your event roster to queue. ***");
					break;
				}
				MatchmakingService::AddParty(matchQueueId, *party);
				TeamService::NotifyTeamQueued(party->party_id, matchQueueId,
					cfg ? cfg->name_msg_id : 0);
				break;
			}

			send_match_join_response(matchQueueId, matchFilters);
			break;
		}
		case GA_U::MATCH_LEAVE: {
			Logger::Log("tcp", "[%s] Received: MATCH_LEAVE [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);

			// Teamed: only the leader can pull the team out of queue. The
			// dequeue sends "you left the match queue" + clears every member's
			// HUD via the composition-change path.
			if (TeamService::IsTeamed(session_guid_)) {
				if (!TeamService::IsLeader(session_guid_)) {
					send_team_system_message(TeamService::MSG_QUEUE_LEADER_ONLY, "");
					break;
				}
				TeamService::DequeueForCompositionChange(session_guid_);
				break;
			}

			send_match_leave_response();
			break;
		}
		case GA_U::MATCH_ACCEPT:
			Logger::Log("tcp", "[%s] Received: MATCH_ACCEPT [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			send_match_accept_response();
			break;
		case GA_U::AGENCY_GET_ROSTER:
			Logger::Log("tcp", "[%s] Received: AGENCY_GET_ROSTER [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			send_agency_get_roster_response();
			break;
		case GA_U::AGENCY_CREATE: {
			Logger::Log("tcp", "[%s] Received: AGENCY_CREATE [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			PacketView pkt(data + 6, length - 6);
			handle_agency_create(pkt);
			break;
		}
		// Solo leader disband: "remove" on the last member confirms as a disband.
		// The client may send DISBAND, LEAVE, or a self-targeted REMOVE — all mean
		// "delete my agency" for a solo leader, so route them together.
		case GA_U::AGENCY_DISBAND:
		case GA_U::AGENCY_LEAVE:
		case GA_U::AGENCY_REMOVE:
		case GA_U::AGENCY_PLAYER_REMOVE: {
			Logger::Log("tcp", "[%s] Received: AGENCY disband/leave/remove [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			PacketView pkt(data + 6, length - 6);
			// A PLAYER_ID that isn't mine = kicking that member; anything else
			// (no target, or myself) is the leave/disband path.
			const int64_t target = (int64_t)pkt.Read4B(GA_T::PLAYER_ID).value_or(0);
			if (target != 0 && target != selected_character_id_) {
				handle_agency_kick(target);
				break;
			}
			handle_agency_disband();
			break;
		}
		case GA_U::AGENCY_SET_NOTE: {
			Logger::Log("tcp", "[%s] Received: AGENCY_SET_NOTE [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			PacketView pkt(data + 6, length - 6);
			handle_agency_set_note(pkt);
			break;
		}
		case GA_U::AGENCY_UPDATE_RECRUITING: {
			Logger::Log("tcp", "[%s] Received: AGENCY_UPDATE_RECRUITING [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			PacketView pkt(data + 6, length - 6);
			handle_agency_update_recruiting(pkt);
			break;
		}
		case GA_U::AGENCY_SET_OWNER: {
			Logger::Log("tcp", "[%s] Received: AGENCY_SET_OWNER [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			PacketView pkt(data + 6, length - 6);
			handle_agency_set_owner(pkt);
			break;
		}
		case GA_U::AGENCY_UPDATE_RANKS: {
			Logger::Log("tcp", "[%s] Received: AGENCY_UPDATE_RANKS [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			PacketView pkt(data + 6, length - 6);
			handle_agency_update_ranks(pkt);
			break;
		}
		case GA_U::AGENCY_PROMOTE:
		case GA_U::AGENCY_DEMOTE: {
			Logger::Log("tcp", "[%s] Received: AGENCY_PROMOTE/DEMOTE [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			PacketView pkt(data + 6, length - 6);
			handle_agency_rank_change(pkt, packet_type == GA_U::AGENCY_PROMOTE);
			break;
		}
		case GA_U::AGENCY_INVITE: {
			Logger::Log("tcp", "[%s] Received: AGENCY_INVITE [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			PacketView pkt(data + 6, length - 6);
			handle_agency_invite(pkt);
			break;
		}
		// UC has ONE native for both answers — ATgPlayerController::AgencyAccept(bool
		// bAccepted) (TgPlayerController.uc) — so the accept/decline split is assumed
		// to be 0xB7 vs 0xB8 (both opcodes exist). LogData confirms on first test; if
		// decline arrives as 0xB7 + a flag field, gate the join on that flag here.
		case GA_U::AGENCY_ACCEPT_INVITE:
			Logger::Log("tcp", "[%s] Received: AGENCY_ACCEPT_INVITE [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			handle_agency_accept();
			break;
		case GA_U::AGENCY_REJECT_INVITE: {
			Logger::Log("tcp", "[%s] Received: AGENCY_REJECT_INVITE [0x%04X]\n", Logger::GetTime(), packet_type);
			std::lock_guard<std::mutex> lock(pending_agency_mutex_);
			pending_agency_invites_.erase(user_id_);
			break;
		}
		case GA_U::ALLIANCE_GET_MEMBER_LIST:
			Logger::Log("tcp", "[%s] Received: ALLIANCE_GET_MEMBER_LIST [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			send_alliance_member_list_response();
			break;
		case GA_U::ALLIANCE_CREATE: {
			Logger::Log("tcp", "[%s] Received: ALLIANCE_CREATE [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			PacketView pkt(data + 6, length - 6);
			handle_alliance_create(pkt);
			break;
		}
		case GA_U::ALLIANCE_DISBAND:
			Logger::Log("tcp", "[%s] Received: ALLIANCE_DISBAND [0x%04X]\n", Logger::GetTime(), packet_type);
			handle_alliance_disband();
			break;
		case GA_U::ALLIANCE_REMOVE: {
			Logger::Log("tcp", "[%s] Received: ALLIANCE_REMOVE [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			PacketView pkt(data + 6, length - 6);
			handle_alliance_remove(pkt);
			break;
		}
		case GA_U::ALLIANCE_INVITE: {
			Logger::Log("tcp", "[%s] Received: ALLIANCE_INVITE [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			PacketView pkt(data + 6, length - 6);
			handle_alliance_invite(pkt);
			break;
		}
		case GA_U::ALLIANCE_ACCEPT_INVITE: {
			Logger::Log("tcp", "[%s] Received: ALLIANCE_ACCEPT_INVITE [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			handle_alliance_accept();
			break;
		}
		case GA_U::ALLIANCE_REJECT_INVITE: {
			Logger::Log("tcp", "[%s] Received: ALLIANCE_REJECT_INVITE [0x%04X]\n", Logger::GetTime(), packet_type);
			int64_t my_agency = Database::GetAgencyIdForUser(user_id_);
			if (my_agency != 0) {
				std::lock_guard<std::mutex> lock(pending_alliance_mutex_);
				pending_alliance_invites_.erase(my_agency);
			}
			break;
		}
		case GA_U::QUERY_PLAYERS: {
			Logger::Log("tcp", "[%s] Received: QUERY_PLAYERS [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			PacketView pkt(data + 6, length - 6);
			send_query_players_response(pkt);
			break;
		}
		case GA_U::PLAYER_COMMAND: {
			PacketView pkt(data + 6, length - 6);
			handle_player_command(pkt);
			break;
		}
		case GA_U::FRIEND_GET_LIST:
			send_friends_list();
			break;
		case GA_U::FRIEND_UPDATE: {
			PacketView pkt(data + 6, length - 6);
			handle_friend_update(pkt);
			// No incoming FRIEND_UPDATE handler on the client — ack every
			// update by re-sending the full list (client re-renders on 0x1AE).
			send_friends_list();
			break;
		}
		case GA_U::TEAM_INVITE: {
			Logger::Log("tcp", "[%s] Received: TEAM_INVITE [0x%04X], item count: %d\n", Logger::GetTime(), packet_type, item_count);
			PacketView pkt(data + 6, length - 6);
			std::string target = pkt.ReadString(GA_T::PLAYER_NAME).value_or("");
			if (target.empty() || session_guid_.empty()) {
				Logger::Log("tcp", "[TCP] TEAM_INVITE dropped (target='%s' guid='%s')\n",
					target.c_str(), session_guid_.c_str());
				break;
			}
			// Ignore gate: invitee has the inviter on their F3 ignore list —
			// the invite is never delivered, inviter gets the same chat line
			// as a blocked whisper.
			if (Database::IsIgnoring(target, player_name)) {
				Logger::Log("friends", "[Friends] team invite blocked: '%s' ignores '%s'\n",
					target.c_str(), player_name.c_str());
				ChatSession::SystemMessageTo(player_name,
					"*** " + target + " is ignoring you ***");
				break;
			}
			TeamService::RequestInvite(session_guid_, player_name, target);
			break;
		}
		case GA_U::TEAM_ACCEPT:
			// Bare frame — the invitee accepted the invitation popup.
			Logger::Log("tcp", "[%s] Received: TEAM_ACCEPT [0x%04X]\n", Logger::GetTime(), packet_type);
			if (!session_guid_.empty())
				TeamService::AcceptInvite(session_guid_);
			break;
		case GA_U::TEAM_LEAVE:
			// Bare frame — popup decline OR leave-team; TeamService routes.
			Logger::Log("tcp", "[%s] Received: TEAM_LEAVE [0x%04X]\n", Logger::GetTime(), packet_type);
			if (!session_guid_.empty())
				TeamService::HandleLeave(session_guid_);
			break;
		case GA_U::TEAM_KICK: {
			// C→S: team leader removes a member from the team.
			// Payload: CHARACTER_ID of the member to kick.
			Logger::Log("tcp", "[%s] Received: TEAM_KICK [0x%04X]\n", Logger::GetTime(), packet_type);
			PacketView pkt(data + 6, length - 6);
			int64_t target_char_id = (int64_t)pkt.Read4B(GA_T::CHARACTER_ID).value_or(0);
			if (!session_guid_.empty() && target_char_id != 0)
				TeamService::KickMember(session_guid_, target_char_id);
			break;
		}
		case GA_U::GROUP_SET_LEADER: {
			// C→S: current leader promotes a team member to leader.
			// Payload: CHARACTER_ID of the member to promote.
			Logger::Log("tcp", "[%s] Received: GROUP_SET_LEADER [0x%04X]\n", Logger::GetTime(), packet_type);
			PacketView pkt(data + 6, length - 6);
			int64_t target_char_id = (int64_t)pkt.Read4B(GA_T::CHARACTER_ID).value_or(0);
			if (!session_guid_.empty() && target_char_id != 0)
				TeamService::PromoteLeader(session_guid_, target_char_id);
			break;
		}
		case GA_U::SEND_PLAYER_SKILLS: {
			// CGameClient::SendSkillsToServer @ 0x1141fd00 sends this when the player
			// hits Save on the skill tree. Payload carries a DATA_SET_CHARACTER_SKILLS
			// array; each record is {SKILL_GROUP_ID, SKILL_ID, POINTS_ALLOCATED}.
			// Persist the allocation and echo the saved state back so the UI picks up
			// the authoritative values.
			Logger::Log("tcp", "[%s] Received: SEND_PLAYER_SKILLS [0x%04X], item count: %d\n",
				Logger::GetTime(), packet_type, item_count);

			if (selected_character_id_ == 0) {
				Logger::Log("tcp", "[%s] SEND_PLAYER_SKILLS: no selected character, dropping\n",
					Logger::GetTime());
				break;
			}

			PacketView pkt(data + 6, length - 6);
			std::vector<SkillRow> skills;
			for (const auto& rec : pkt.GetDataSet(GA_T::DATA_SET_CHARACTER_SKILLS)) {
				SkillRow row{};
				row.skill_group_id = (int)rec.Read4B(GA_T::SKILL_GROUP_ID).value_or(0);
				row.skill_id       = (int)rec.Read4B(GA_T::SKILL_ID).value_or(0);
				row.points         = (int)rec.Read4B(GA_T::POINTS_ALLOCATED).value_or(0);
				// The client only emits rows with points > 0, but guard anyway.
				if (row.skill_group_id && row.skill_id && row.points > 0)
					skills.push_back(row);
			}

			Logger::Log("tcp", "[TCP] SEND_PLAYER_SKILLS: charId=%lld parsed %d skill rows\n",
				(long long)selected_character_id_, (int)skills.size());

			PlayerSessionStore::SetSkillsForCharacter(
				selected_character_id_, (int)item_profile_id_, skills);
			SkillTreeCatalog::InvalidateCache(selected_character_id_);

			// Echo back so the UI updates; also refreshes LAST_RESPEC_DATETIME client-side.
			send_player_skills_response();
			break;
		}
		default:
			Logger::Log("tcp", "[%s] Received unknown packet type: %04X, raw data:\n", Logger::GetTime(), packet_type);
			LogData(data, length);
			break;
	}

}

void TcpSession::send_match_join_response(uint32_t matchQueueId, uint32_t matchFilters) {
    // DLC gate: the queue list already hides fully-locked queues, but a
    // crafted MATCH_JOIN must not bypass it.
    auto cfg = MatchmakingService::GetQueueConfig(matchQueueId);
    if (cfg && !QueuePlayableWithDlc(*cfg, Database::GetInstalledDlcIds(user_id_))) {
        Logger::Log("tcp", "[TcpSession] MATCH_JOIN: queue %u DLC-locked for user %lld\n",
            matchQueueId, (long long)user_id_);
        ChatSession::SystemMessageToGuid(session_guid_,
            "*** Cannot queue: this queue needs DLC maps you don't have installed (see the launcher's DLC section). ***");
        return;
    }

    current_match_queue_id_ = matchQueueId;

    // -togglesolomode preference — stamped here so the matchmaking rule can
    // give the player a private PARTY_LOCKED instance (CoopMatchRule).
    const bool solo_mode = Database::GetUserPreference(user_id_, "solo_mode") == "1";

    QueuedPlayer player;
    player.session_guid = session_guid_;
    player.profile_id = selected_profile_id_;
    player.user_id = user_id_;  // drives the queue's requires_pvp_verification gate
    player.solo_lock = solo_mode;
    player.joined_at = std::chrono::steady_clock::now();

		{
			auto session_info = PlayerSessionStore::GetByGuidPtr(session_guid_);
			if (session_info) {
				player.difficulty_override = session_info->difficulty_override;	//- ] consume and reset
				session_info->difficulty_override.zero();												//- ]
				//Logger::Log ("skal","[TcpSession::send_match_join_response] - difficulty override = %.2f/%.2f\n",player.difficulty_override.HP,player.difficulty_override.Dmg);
			} else {
				//Logger::Log ("skal","[TcpSession::send_match_join_response] - no session !?\n");
			}
		}

    MatchmakingService::AddPlayer(matchQueueId, player);

    // Drive the AgentInfo HUD "IN QUEUE: <name>" panel + leave-queue keybind.
    send_match_queue_status(matchQueueId, cfg ? cfg->name_msg_id : 0);

    // Chat confirmation via the vt[+0x54] display route (opcode-agnostic).
    send_team_system_message(18306, "");  // "You have joined a match queue."

    // Solo-mode reminder. Group queues (min_players_to_pop > 1: merc/ddr/sr)
    // can't spawn a 1-player instance — the flag is inert there and the
    // player is matched normally (mirrors the CoopMatchRule gate).
    if (solo_mode) {
        const bool solo_capable = cfg && cfg->min_players_to_pop <= 1;
        ChatSession::SystemMessageToGuid(session_guid_, solo_capable
            ? "*** Solo mode is ON - your mission will be locked to you. "
              "Type -togglesolomode to turn it off. ***"
            : "*** Solo mode does not apply to this group queue — "
              "you will be matched normally. ***");
    }
}

void TcpSession::send_match_leave_response() {
    const bool was_queued = current_match_queue_id_ != 0;
    MatchmakingService::RemovePlayer(session_guid_);
    send_match_queue_status(0, 0);  // hide the HUD queue panel
    if (was_queued)
        send_team_system_message(18308, "");  // "You have left the match queue"
    current_match_queue_id_       = 0;
    // Also clear the invitation-side state in case MATCH_LEAVE arrived
    // between MATCH_INVITATION and MATCH_ACCEPT (player declined the popup
    // by leaving the queue). Otherwise pending_match_instance_id_ would
    // stick around and a later MATCH_ACCEPT could route them to a stale
    // instance.
    pending_match_instance_id_    = 0;
    pending_match_game_mode_.clear();
    pending_match_task_force_     = 1;
}

void TcpSession::send_match_invitation(int64_t instance_id, const std::string& game_mode, int task_force) {
    pending_match_instance_id_ = instance_id;
    pending_match_game_mode_ = game_mode;
    pending_match_task_force_ = task_force;

    std::vector<uint8_t> response;

    uint16_t packet_type = GA_U::MATCH_INVITATION;
    // 0xE4 routes through the SAME vt[+0x6c] handler as MATCH_JOIN before
    // showing the popup, and the client's get_int32_t ZEROES the stored
    // queue-state fields when absent — a bare frame wipes the HUD's
    // "IN QUEUE" state the instant the queue pops. Carry the fields.
    uint16_t item_count = 3;

    append(response, packet_type & 0xFF, packet_type >> 8);
    append(response, item_count & 0xFF, item_count >> 8);

    auto cfg = MatchmakingService::GetQueueConfig(current_match_queue_id_);
    Write4B(response, GA_T::MATCH_QUEUE_ID, current_match_queue_id_);
    Write4B(response, GA_T::NAME_MSG_ID, cfg ? cfg->name_msg_id : 0);
    Write4B(response, GA_T::PENALTY_SECONDS, 0);

    send_response(response);

    Logger::Log("tcp", "[TcpSession] Sent MATCH_INVITATION to %s (instance %lld)\n",
        player_name.c_str(), (long long)instance_id);
}

void TcpSession::DeliverMatchInvitation(const std::string& session_guid, int64_t instance_id, const std::string& game_mode, int task_force) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    auto it = g_sessions_.find(session_guid);
    if (it == g_sessions_.end()) return;
    auto session = it->second.lock();
    if (!session) return;
    session->send_match_invitation(instance_id, game_mode, task_force);
}

void TcpSession::send_team_system_message(uint32_t msg_id, const std::string& player_name) {
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::TEAM_INVITE;
	uint16_t item_count = player_name.empty() ? 1 : 2;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	Write4B(response, GA_T::MSG_ID, msg_id);
	if (!player_name.empty())
		WriteString(response, GA_T::PLAYER_NAME, player_name);

	send_response(response);
}

void TcpSession::send_team_invitation_popup(const std::string& leader_name) {
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::TEAM_INVITATION;
	uint16_t item_count = 2;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	Write4B(response, GA_T::MSG_ID, TeamService::MSG_INVITATION_POPUP);
	WriteString(response, GA_T::LEADER_NAME, leader_name);

	send_response(response);
}

void TcpSession::send_match_queue_status(uint32_t queue_id, uint32_t name_msg_id,
                                         uint32_t penalty_seconds) {
	// S→C MATCH_JOIN (0xE1) → CGameClient vt[+0x6c] @ 0x1091fe40 stores
	// queue id / name msg id / deserter penalty at CGameClient+0xb0..0xc0;
	// TgUIPrimaryHUD_AgentInfo::UpdateQueueValues (0x114d6ae0) renders them
	// as "IN QUEUE: <name>" + leave-queue keybind (or DESERTER countdown).
	// All fields written explicitly — the client stores into persistent
	// fields, so absent fields would keep stale values. queue_id=0 hides.
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::MATCH_JOIN;
	uint16_t item_count = 3;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	Write4B(response, GA_T::MATCH_QUEUE_ID, queue_id);
	Write4B(response, GA_T::NAME_MSG_ID, name_msg_id);
	// Write4B(response, GA_T::STATUS_CODE, 608);
	Write4B(response, GA_T::PENALTY_SECONDS, penalty_seconds);

	Logger::Log("tcp", "[TcpSession] send_match_queue_status guid=%s queue=%u nameMsg=%u penalty=%u\n",
		session_guid_.c_str(), queue_id, name_msg_id, penalty_seconds);

	send_response(response);
}

void TcpSession::send_team_invite_expired() {
	std::vector<uint8_t> response;

	// The client's 0x4C handler reads no fields — it just drops the queued
	// team-invitation node and dismisses the popup.
	uint16_t packet_type = GA_U::TEAM_EXPIRED_INVITE;
	uint16_t item_count = 0;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	send_response(response);
}

void TcpSession::send_team_update(const TeamRoster& roster) {
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::TEAM_UPDATE;
	uint16_t item_count = 6;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	// Do NOT send SETTING_FLAGS (0x0474) — its presence flips the client
	// parser into the settings-only branch and the roster is ignored.
	Write4B(response, GA_T::TEAM_MODE, roster.team_mode);
	Write4B(response, GA_T::TEAM_ID, (uint32_t)roster.team_id);
	Write4B(response, GA_T::OWNER_AGENCY_ID, 0);
	Write4B(response, GA_T::OWNER_ALLIANCE_ID, 0);
	Write4B(response, GA_T::LEADER_CHARACTER_ID, (uint32_t)roster.leader_character_id);

	append(response, GA_T::DATA_SET & 0xFF, GA_T::DATA_SET >> 8);
	append(response, roster.rows.size() & 0xFF, (roster.rows.size() >> 8) & 0xFF);
	for (const auto& row : roster.rows) {
		append(response, 0x0B, 0x00);  // 11 fields per member
		Write4B(response, GA_T::CHARACTER_ID, (uint32_t)row.character_id);
		WriteString(response, GA_T::PLAYER_NAME, row.player_name);
		Write4B(response, GA_T::PROFILE_ID, row.profile_id);
		// 0xC2 is wire-string typed; the parser coerces digits via _wtoi.
		WriteString(response, GA_T::CLASS_MSG_ID, std::to_string(row.class_msg_id));
		Write4B(response, GA_T::STATUS_MSG_ID, row.status_msg_id);
		Write4B(response, GA_T::MAP_NAME_MSG_ID, row.map_name_msg_id);
		Write4B(response, GA_T::LEVEL, row.level);
		WriteFloat(response, GA_T::SKILL_RATING, row.skill_rating);
		Write1B(response, GA_T::OFFLINE_FLAG, row.offline ? 1 : 0);
		WriteString(response, GA_T::AGENCY_NAME, row.agency_name);
		WriteString(response, GA_T::ALLIANCE_NAME, row.alliance_name);
	}

	send_response(response);
}

void TcpSession::DeliverTeamUpdate(const std::string& session_guid,
                                   const TeamRoster& roster) {
	std::lock_guard<std::mutex> lock(sessions_mutex_);
	auto it = g_sessions_.find(session_guid);
	if (it == g_sessions_.end()) return;
	auto session = it->second.lock();
	if (!session) return;
	session->send_team_update(roster);
}

void TcpSession::DeliverTeamSystemMessage(const std::string& session_guid,
                                          uint32_t msg_id, const std::string& player_name) {
	std::lock_guard<std::mutex> lock(sessions_mutex_);
	auto it = g_sessions_.find(session_guid);
	if (it == g_sessions_.end()) return;
	auto session = it->second.lock();
	if (!session) return;
	session->send_team_system_message(msg_id, player_name);
}

void TcpSession::DeliverTeamInvitation(const std::string& session_guid,
                                       const std::string& leader_name) {
	std::lock_guard<std::mutex> lock(sessions_mutex_);
	auto it = g_sessions_.find(session_guid);
	if (it == g_sessions_.end()) return;
	auto session = it->second.lock();
	if (!session) return;
	session->send_team_invitation_popup(leader_name);
}

void TcpSession::DeliverTeamInviteExpired(const std::string& session_guid) {
	std::lock_guard<std::mutex> lock(sessions_mutex_);
	auto it = g_sessions_.find(session_guid);
	if (it == g_sessions_.end()) return;
	auto session = it->second.lock();
	if (!session) return;
	session->send_team_invite_expired();
}

void TcpSession::DeliverMatchQueueStatus(const std::string& session_guid,
                                         uint32_t queue_id, uint32_t name_msg_id) {
	std::lock_guard<std::mutex> lock(sessions_mutex_);
	auto it = g_sessions_.find(session_guid);
	if (it == g_sessions_.end()) return;
	auto session = it->second.lock();
	if (!session) return;
	session->current_match_queue_id_ = queue_id;
	session->send_match_queue_status(queue_id, name_msg_id);
}

void TcpSession::DeliverMatchCancelled(const std::string& session_guid, const char* reason) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    auto it = g_sessions_.find(session_guid);
    if (it == g_sessions_.end()) return;
    auto session = it->second.lock();
    if (!session) return;
    MatchmakingService::RemoveReadyMatchReservation(session_guid, reason);
    Logger::Log("tcp", "[TcpSession] Match cancelled for guid=%s (reason: %s) — clearing queue/match state\n",
        session_guid.c_str(), reason ? reason : "unspecified");
    session->current_match_queue_id_       = 0;
    session->pending_match_instance_id_    = 0;
    session->pending_match_game_mode_.clear();
    session->pending_match_task_force_     = 1;
    // GET_TICKET_INFO polling picks up CURRENT_MATCH_QUEUE_ID=0 for the
    // queue menu; the HUD panel needs the explicit clear frame.
    session->send_match_queue_status(0, 0);
}

void TcpSession::send_match_accept_response() {
    if (pending_match_instance_id_ == 0) {
        Logger::Log("tcp", "[TcpSession] MATCH_ACCEPT from %s but no pending instance\n", player_name.c_str());
        return;
    }

    auto instance = InstanceRegistry::GetInstanceById(pending_match_instance_id_);
    if (!instance || instance->state != "READY") {
        Logger::Log("tcp", "[TcpSession] MATCH_ACCEPT: instance %lld not ready\n",
            (long long)pending_match_instance_id_);
        MatchmakingService::RemoveReadyMatchReservation(
            pending_match_instance_id_, session_guid_, "match accept target not ready");
        pending_match_instance_id_ = 0;
        return;
    }

    Logger::Log("tcp", "[TcpSession] MATCH_ACCEPT from %s — registering with instance %lld then sending go_play\n",
        player_name.c_str(), (long long)instance->instance_id);

    // Build PLAYER_REGISTER JSON with full character state (same as initiate_player_register_and_go_play).
    nlohmann::json reg;
    reg["type"]         = IpcProtocol::MSG_PLAYER_REGISTER;
    reg["session_guid"] = session_guid_;
    reg["profile_id"]   = selected_profile_id_;
    reg["player_name"]  = player_name;
    reg["user_id"]      = user_id_;
    reg["character_id"] = selected_character_id_;
    reg["task_force"]   = pending_match_task_force_;

    auto charInfo = PlayerSessionStore::GetCharacterById(selected_character_id_);
    if (charInfo) {
        reg["head_asm_id"]          = charInfo->head_asm_id;
        reg["gender_type_value_id"] = charInfo->gender_type_value_id;
        reg["morph_data"]           = HexUtils::hex_encode(charInfo->morph_data);
    } else {
        reg["head_asm_id"]          = 0;
        reg["gender_type_value_id"] = 0;
        reg["morph_data"]           = "";
    }

    // Mirror the skill-tree embedding from initiate_player_register_and_go_play
    // so a match-accept spawn gets the same skill effects as a home-map spawn.
    {
        const int item_profile_id =
            PlayerSessionStore::GetCurrentItemProfile(selected_character_id_);
        this->item_profile_id_ = item_profile_id;
        reg["current_item_profile_id"] = item_profile_id;
        nlohmann::json skillsArr = nlohmann::json::array();
        for (const auto& s : PlayerSessionStore::GetSkillsForCharacter(
                 selected_character_id_, item_profile_id)) {
            nlohmann::json row;
            row["skill_group_id"] = s.skill_group_id;
            row["skill_id"]       = s.skill_id;
            row["points"]         = s.points;
            skillsArr.push_back(row);
        }
        reg["skills"] = skillsArr;
        reg["last_respec_at"] = PlayerSessionStore::GetLastRespecAt(selected_character_id_);
    }

    // Send PLAYER_REGISTER to the MISSION instance (not home map).
    int64_t target_instance_id = pending_match_instance_id_;
    int target_task_force = pending_match_task_force_;
    if (!IpcServer::SendToInstance(target_instance_id, reg.dump())) {
        Logger::Log("tcp", "[TcpSession] No IPC session for instance %lld — cannot register player %s\n",
            (long long)target_instance_id, player_name.c_str());
        MatchmakingService::RemoveReadyMatchReservation(
            target_instance_id, session_guid_, "match accept target has no IPC session");
        pending_match_instance_id_ = 0;
        pending_match_game_mode_.clear();
        return;
    }

    // Arm 60-second ACK-wait timer, then send go_play on success.
    auto self(shared_from_this());
    pending_ack_timer_ = std::make_shared<asio::steady_timer>(io_ctx_);
    pending_ack_timer_->expires_after(std::chrono::seconds(60));

    auto timer = pending_ack_timer_;
    IpcServer::RegisterPendingAck(session_guid_,
        [this, self, timer, target_instance_id, target_task_force](bool success, int pawn_id) {
            timer->cancel();
            if (!success) {
                Logger::Log("tcp", "[TcpSession] PLAYER_REGISTER ACK failed for %s on mission instance\n",
                    session_guid_.c_str());
                MatchmakingService::RemoveReadyMatchReservation(
                    target_instance_id, session_guid_, "player register ack failed");
                pending_match_instance_id_ = 0;
                pending_match_game_mode_.clear();
                return;
            }

            Logger::Log("tcp", "[TcpSession] PLAYER_REGISTER ACK success for %s pawn_id=%d — sending go_play to mission\n",
                session_guid_.c_str(), pawn_id);

            // The player now lives on the mission instance, not the home
            // instance. Keep assigned_instance_id_ in sync so any subsequent
            // control-server-→-DLL messages (e.g. PLAYER_ACTION /changeteam)
            // route to the right DLL.
            assigned_instance_id_ = target_instance_id;

            // Track player in mission instance
            InstanceRegistry::InsertInstancePlayer(
                target_instance_id, session_guid_, selected_character_id_, target_task_force,
                selected_profile_id_);
            MatchmakingService::RemoveReadyMatchReservation(
                target_instance_id, session_guid_, "player registered in mission");

            auto inst = InstanceRegistry::GetInstanceById(target_instance_id);
            if (!inst || inst->state != "READY") {
                Logger::Log("tcp", "[TcpSession] Mission instance %lld no longer ready\n",
                    (long long)target_instance_id);
                pending_match_instance_id_ = 0;
                pending_match_game_mode_.clear();
                return;
            }

            // Route through the single GSC_GO_PLAY builder so map_game_info
            // resolution applies on this path too. The original duplicate
            // had hardcoded HQ values (22845 / 0x050B / 5716) and was the
            // reason MATCH_ACCEPT-driven launches still saw the fallback.
            send_go_play_to_instance(*inst, target_task_force);

            pending_match_instance_id_ = 0;
            pending_match_game_mode_.clear();
            pending_match_task_force_ = 1;
            current_match_queue_id_ = 0;
            send_match_queue_status(0, 0);  // entering the match — hide HUD queue panel
        });

    pending_ack_timer_->async_wait([this, self, timer](std::error_code ec) {
        if (!ec) {
            Logger::Log("tcp", "[TcpSession] PLAYER_REGISTER ACK timeout for %s on mission instance\n",
                session_guid_.c_str());
            IpcServer::ClearPendingAck(session_guid_);
            MatchmakingService::RemoveReadyMatchReservation(
                pending_match_instance_id_, session_guid_, "player register ack timeout");
            pending_match_instance_id_ = 0;
            pending_match_game_mode_.clear();
        }
    });
}

void TcpSession::send_get_ticket_info_response() {

	auto queues = MatchmakingService::GetEnabledQueueConfigs();

	// DLC gating: hide queues whose entire (enabled) map pool requires packs
	// this account doesn't have installed.
	{
		const auto installed = Database::GetInstalledDlcIds(user_id_);
		std::vector<QueueConfig> visible;
		visible.reserve(queues.size());
		for (auto& cfg : queues) {
			if (QueuePlayableWithDlc(cfg, installed))
				visible.push_back(std::move(cfg));
		}
		queues = std::move(visible);
	}

	std::vector<uint8_t> response;

	const uint16_t packet_type = GA_U::GET_TICKET_INFO;
	const uint16_t item_count  = 3;  // TEAM_LEADER_FLAG + CURRENT_MATCH_QUEUE_ID + DATA_SET

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count  & 0xFF, item_count  >> 8);

	// Unteamed players queue for themselves; teamed non-leaders lose the
	// join button (only the leader queues the team).
	const bool can_queue = !TeamService::IsTeamed(session_guid_)
	                    || TeamService::IsLeader(session_guid_);
	Write1B(response, GA_T::TEAM_LEADER_FLAG, can_queue ? 0x1 : 0x0);
	Write4B(response, GA_T::CURRENT_MATCH_QUEUE_ID, current_match_queue_id_);

	append(response, GA_T::DATA_SET & 0xFF, GA_T::DATA_SET >> 8);
	append(response, (uint8_t)(queues.size() & 0xFF), (uint8_t)(queues.size() >> 8));

	for (const auto& cfg : queues) {
		TicketInfoEncoder::EncodeRecord(response, cfg, RuntimeStats::ForQueue(cfg.queue_id));
	}

	send_response(response);

	// ─── Reference templates for queue rows we haven't added yet. ────────────
	// Kept for documentation while implementing new queue types — copy the
	// magic numbers you need and seed them into ga_queues / ga_map_pool_entries.
	// Compiled out; the active encode path is TicketInfoEncoder above.
#if 0
		// MATCH_QUEUE_ID 5 — Low security (commonwealth missions, tier 1)
		append(response, 0x1c, 0x00);  // inner item count
			Write4B(response, GA_T::QUEUE_TYPE_VALUE_ID, 0x000003fd);
			Write4B(response, GA_T::MATCH_QUEUE_ID, 0x00000005);
			Write4B(response, GA_T::NAME_MSG_ID, 0x0000d8a1); // Low security
			Write4B(response, GA_T::DESC_MSG_ID, 0x0000d8a0);
			Write4B(response, GA_T::ICON_ID, 0x00000219);
			Write4B(response, GA_T::PLAYER_COUNT, 0x00000000);
			Write4B(response, GA_T::MAX_PLAYERS_PER_SIDE, 0x0000000a);
			Write4B(response, GA_T::MIN_PLAYERS_PER_TEAM, 0x00000001);
			Write4B(response, GA_T::MAX_PLAYERS_PER_TEAM, 0x0000000a);
			Write4B(response, GA_T::INSTANCE_COUNT, 0x00000000);
			Write4B(response, GA_T::LEVEL_MIN, 0x00000001);
			Write4B(response, GA_T::LEVEL_MAX, 0x000000c8);
			Write4B(response, GA_T::TAB, 0x000001bb);
			WriteFloat(response, GA_T::MAP_X, 6.0f);
			Write4B(response, GA_T::MAP_Y, 0x00);
			WriteNBytes(response, GA_T::MAP_ACTIVE_FLAG, {0x01, 0x00, 0x79});
			Write4B(response, GA_T::MAP_ICON_TEXTURE_RES_ID, 0x00001406);
			Write4B(response, GA_T::VIDEO_RES_ID, 0x00000000);
			Write4B(response, GA_T::LOCATION_VALUE_ID, 0x000005c5);
			WriteNBytes(response, GA_T::DOUBLE_AGENT_FLAG, {0x01, 0x00, 0x6e});
			Write4B(response, GA_T::SYS_SITE_ID, 0x00000000);
			Write4B(response, GA_T::SORT_ORDER, 0x00000000);
			WriteNBytes(response, GA_T::BONUS_QUEUE_FLAG, {0x00, 0x08, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
			Write4B(response, GA_T::DIFFICULTY_VALUE_ID, 0x00000404);
			WriteNBytes(response, GA_T::ACTIVE_FLAG, {0x01, 0x00, 0x79});
			append(response, GA_T::DATA_SET_PROFILE_COUNTS & 0xFF, GA_T::DATA_SET_PROFILE_COUNTS >> 8);
			append(response, 0x00, 0x00);        // count elements
			Write1B(response, GA_T::LOCKED_FLAG, 0x00);

		// MATCH_QUEUE_ID 6 — Medium security
		append(response, 0x1c, 0x00);  // inner item count
			Write4B(response, GA_T::QUEUE_TYPE_VALUE_ID, 0x000003fd);
			Write4B(response, GA_T::MATCH_QUEUE_ID, 0x00000006);
			Write4B(response, GA_T::NAME_MSG_ID, 0x0000a1f7); // Medium security
			Write4B(response, GA_T::DESC_MSG_ID, 0x0000a1f6);
			Write4B(response, GA_T::ICON_ID, 0x00000219);
			Write4B(response, GA_T::PLAYER_COUNT, 0x00000000);
			Write4B(response, GA_T::MAX_PLAYERS_PER_SIDE, 0x0000000a);
			Write4B(response, GA_T::MIN_PLAYERS_PER_TEAM, 0x00000001);
			Write4B(response, GA_T::MAX_PLAYERS_PER_TEAM, 0x0000000a);
			Write4B(response, GA_T::INSTANCE_COUNT, 0x00000000);
			Write4B(response, GA_T::LEVEL_MIN, 0x00000001);
			Write4B(response, GA_T::LEVEL_MAX, 0x000000c8);
			Write4B(response, GA_T::TAB, 0x000001bb);
			WriteFloat(response, GA_T::MAP_X, 6.0f);
			Write4B(response, GA_T::MAP_Y, 0x00);
			WriteNBytes(response, GA_T::MAP_ACTIVE_FLAG, {0x01, 0x00, 0x79});
			Write4B(response, GA_T::MAP_ICON_TEXTURE_RES_ID, 0x00001406);
			Write4B(response, GA_T::VIDEO_RES_ID, 0x00000000);
			Write4B(response, GA_T::LOCATION_VALUE_ID, 0x000005c5);
			WriteNBytes(response, GA_T::DOUBLE_AGENT_FLAG, {0x01, 0x00, 0x6e});
			Write4B(response, GA_T::SYS_SITE_ID, 0x00000000);
			Write4B(response, GA_T::SORT_ORDER, 0x00000000);
			WriteNBytes(response, GA_T::BONUS_QUEUE_FLAG, {0x00, 0x08, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
			Write4B(response, GA_T::DIFFICULTY_VALUE_ID, 0x00000405);
			WriteNBytes(response, GA_T::ACTIVE_FLAG, {0x01, 0x00, 0x79});
			append(response, GA_T::DATA_SET_PROFILE_COUNTS & 0xFF, GA_T::DATA_SET_PROFILE_COUNTS >> 8);
			append(response, 0x00, 0x00);        // count elements
			Write1B(response, GA_T::LOCKED_FLAG, 0x00);

		// MATCH_QUEUE_ID 7 — High security
		append(response, 0x1c, 0x00);  // inner item count
			Write4B(response, GA_T::QUEUE_TYPE_VALUE_ID, 0x000003fd);
			Write4B(response, GA_T::MATCH_QUEUE_ID, 0x00000007);
			Write4B(response, GA_T::NAME_MSG_ID, 0x0000a1f9); // High security
			Write4B(response, GA_T::DESC_MSG_ID, 0x0000a1f8);
			Write4B(response, GA_T::ICON_ID, 0x00000219);
			Write4B(response, GA_T::PLAYER_COUNT, 0x00000000);
			Write4B(response, GA_T::MAX_PLAYERS_PER_SIDE, 0x0000000a);
			Write4B(response, GA_T::MIN_PLAYERS_PER_TEAM, 0x00000001);
			Write4B(response, GA_T::MAX_PLAYERS_PER_TEAM, 0x0000000a);
			Write4B(response, GA_T::INSTANCE_COUNT, 0x00000000);
			Write4B(response, GA_T::LEVEL_MIN, 0x00000001);
			Write4B(response, GA_T::LEVEL_MAX, 0x000000c8);
			Write4B(response, GA_T::TAB, 0x000001bb);
			WriteFloat(response, GA_T::MAP_X, 6.0f);
			Write4B(response, GA_T::MAP_Y, 0x00);
			WriteNBytes(response, GA_T::MAP_ACTIVE_FLAG, {0x01, 0x00, 0x79});
			Write4B(response, GA_T::MAP_ICON_TEXTURE_RES_ID, 0x00001406);
			Write4B(response, GA_T::VIDEO_RES_ID, 0x00000000);
			Write4B(response, GA_T::LOCATION_VALUE_ID, 0x000005c5);
			WriteNBytes(response, GA_T::DOUBLE_AGENT_FLAG, {0x01, 0x00, 0x6e});
			Write4B(response, GA_T::SYS_SITE_ID, 0x00000000);
			Write4B(response, GA_T::SORT_ORDER, 0x00000000);
			WriteNBytes(response, GA_T::BONUS_QUEUE_FLAG, {0x00, 0x08, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
			Write4B(response, GA_T::DIFFICULTY_VALUE_ID, 0x00000406);
			WriteNBytes(response, GA_T::ACTIVE_FLAG, {0x01, 0x00, 0x79});
			append(response, GA_T::DATA_SET_PROFILE_COUNTS & 0xFF, GA_T::DATA_SET_PROFILE_COUNTS >> 8);
			append(response, 0x00, 0x00);        // count elements
			Write1B(response, GA_T::LOCKED_FLAG, 0x00);

		// MATCH_QUEUE_ID 8 — Maximum security (header only; rest of fields follow the same pattern as 5/6/7)
		// Write4B(response, GA_T::MATCH_QUEUE_ID, 0x00000008);
		// Write4B(response, GA_T::NAME_MSG_ID,    0x0000a1fa); // Maximum security

		// MATCH_QUEUE_ID 1 — Ultra max (Commonwealth Prime) — ALREADY SEEDED in ga_queues
		// MATCH_QUEUE_ID 2 — Mercenary / PvP                — ALREADY SEEDED in ga_queues

		// MATCH_QUEUE_ID 10 — Ultra max security (Sonoran Desert)
		append(response, 0x1c, 0x00);  // inner item count
			Write4B(response, GA_T::QUEUE_TYPE_VALUE_ID, 0x000003fd);
			Write4B(response, GA_T::MATCH_QUEUE_ID, 0x0000000a);
			Write4B(response, GA_T::NAME_MSG_ID, 0x0000d8a9);
			Write4B(response, GA_T::DESC_MSG_ID, 0x0000d8a8);
			Write4B(response, GA_T::ICON_ID, 0x00000219);
			Write4B(response, GA_T::PLAYER_COUNT, 0x00000000);
			Write4B(response, GA_T::MAX_PLAYERS_PER_SIDE, 0x0000000a);
			Write4B(response, GA_T::MIN_PLAYERS_PER_TEAM, 0x00000001);
			Write4B(response, GA_T::MAX_PLAYERS_PER_TEAM, 0x0000000a);
			Write4B(response, GA_T::INSTANCE_COUNT, 0x00000000);
			Write4B(response, GA_T::LEVEL_MIN, 0x00000005);
			Write4B(response, GA_T::LEVEL_MAX, 0x000000c8);
			Write4B(response, GA_T::TAB, 0x000001bb);
			WriteFloat(response, GA_T::MAP_X, 6.0f);
			Write4B(response, GA_T::MAP_Y, 0x00);
			WriteNBytes(response, GA_T::MAP_ACTIVE_FLAG, {0x01, 0x00, 0x79});
			Write4B(response, GA_T::MAP_ICON_TEXTURE_RES_ID, 0x00001406);
			Write4B(response, GA_T::VIDEO_RES_ID, 0x00000000);
			Write4B(response, GA_T::LOCATION_VALUE_ID, 0x000005cb);
			WriteNBytes(response, GA_T::DOUBLE_AGENT_FLAG, {0x01, 0x00, 0x6e});
			Write4B(response, GA_T::SYS_SITE_ID, 0x00000000);
			Write4B(response, GA_T::SORT_ORDER, 0x00000000);
			WriteNBytes(response, GA_T::BONUS_QUEUE_FLAG, {0x00, 0x08, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
			Write4B(response, GA_T::DIFFICULTY_VALUE_ID, 0x000005bf);
			WriteNBytes(response, GA_T::ACTIVE_FLAG, {0x01, 0x00, 0x79});
			append(response, GA_T::DATA_SET_PROFILE_COUNTS & 0xFF, GA_T::DATA_SET_PROFILE_COUNTS >> 8);
			append(response, 0x00, 0x00);        // count elements
			Write1B(response, GA_T::LOCKED_FLAG, 0x00);

		// MATCH_QUEUE_ID 11 — Ultra max security (Mining Province)
		append(response, 0x1c, 0x00);  // inner item count
			Write4B(response, GA_T::QUEUE_TYPE_VALUE_ID, 0x000003fd);
			Write4B(response, GA_T::MATCH_QUEUE_ID, 0x0000000b);
			Write4B(response, GA_T::NAME_MSG_ID, 0x0000d8a9);
			Write4B(response, GA_T::DESC_MSG_ID, 0x0000d8a8);
			Write4B(response, GA_T::ICON_ID, 0x00000219);
			Write4B(response, GA_T::PLAYER_COUNT, 0x00000000);
			Write4B(response, GA_T::MAX_PLAYERS_PER_SIDE, 0x0000000a);
			Write4B(response, GA_T::MIN_PLAYERS_PER_TEAM, 0x00000001);
			Write4B(response, GA_T::MAX_PLAYERS_PER_TEAM, 0x0000000a);
			Write4B(response, GA_T::INSTANCE_COUNT, 0x00000000);
			Write4B(response, GA_T::LEVEL_MIN, 0x00000005);
			Write4B(response, GA_T::LEVEL_MAX, 0x000000c8);
			Write4B(response, GA_T::TAB, 0x000001bb);
			WriteFloat(response, GA_T::MAP_X, 6.0f);
			Write4B(response, GA_T::MAP_Y, 0x00);
			WriteNBytes(response, GA_T::MAP_ACTIVE_FLAG, {0x01, 0x00, 0x79});
			Write4B(response, GA_T::MAP_ICON_TEXTURE_RES_ID, 0x00001406);
			Write4B(response, GA_T::VIDEO_RES_ID, 0x00000000);
			Write4B(response, GA_T::LOCATION_VALUE_ID, 0x000005c6);
			WriteNBytes(response, GA_T::DOUBLE_AGENT_FLAG, {0x01, 0x00, 0x6e});
			Write4B(response, GA_T::SYS_SITE_ID, 0x00000000);
			Write4B(response, GA_T::SORT_ORDER, 0x00000000);
			WriteNBytes(response, GA_T::BONUS_QUEUE_FLAG, {0x00, 0x08, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
			Write4B(response, GA_T::DIFFICULTY_VALUE_ID, 0x000005bf);
			WriteNBytes(response, GA_T::ACTIVE_FLAG, {0x01, 0x00, 0x79});
			append(response, GA_T::DATA_SET_PROFILE_COUNTS & 0xFF, GA_T::DATA_SET_PROFILE_COUNTS >> 8);
			append(response, 0x00, 0x00);        // count elements
			Write1B(response, GA_T::LOCKED_FLAG, 0x00);

		// MATCH_QUEUE_ID 3 — Double Agent (timed/rotating queue, uses REMAINING_SECONDS)
		append(response, 0x1c, 0x00);  // inner item count
			Write4B(response, GA_T::QUEUE_TYPE_VALUE_ID, 0x000003fd);
			Write4B(response, GA_T::MATCH_QUEUE_ID, 0x00000003);
			Write4B(response, GA_T::NAME_MSG_ID, 0x0000a1fc); // Double Agent
			Write4B(response, GA_T::DESC_MSG_ID, 0x0000a1fb);
			Write4B(response, GA_T::ICON_ID, 0x000001c9);
			Write4B(response, GA_T::PLAYER_COUNT, 0x00000000);
			Write4B(response, GA_T::MAX_PLAYERS_PER_SIDE, 0x00000004);
			Write4B(response, GA_T::MIN_PLAYERS_PER_TEAM, 0x00000001);
			Write4B(response, GA_T::MAX_PLAYERS_PER_TEAM, 0x00000004);
			Write4B(response, GA_T::INSTANCE_COUNT, 0x00000000);
			Write4B(response, GA_T::LEVEL_MIN, 0x00000005);
			Write4B(response, GA_T::LEVEL_MAX, 0x000000c8);
			Write4B(response, GA_T::TAB, 0x000000e8);
			WriteFloat(response, GA_T::MAP_X, 10.0f);
			WriteFloat(response, GA_T::MAP_Y, 0.5f);
			WriteNBytes(response, GA_T::MAP_ACTIVE_FLAG, {0x01, 0x00, 0x79});
			Write4B(response, GA_T::MAP_ICON_TEXTURE_RES_ID, 0x00001406);
			Write4B(response, GA_T::VIDEO_RES_ID, 0x00000000);
			Write4B(response, GA_T::LOCATION_VALUE_ID, 0x000005c5);
			WriteNBytes(response, GA_T::DOUBLE_AGENT_FLAG, {0x01, 0x00, 0x79});
			Write4B(response, GA_T::SYS_SITE_ID, 0x00000000);
			Write4B(response, GA_T::SORT_ORDER, 0x00000004);
			WriteNBytes(response, GA_T::BONUS_QUEUE_FLAG, {0x00, 0x08, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
			Write4B(response, GA_T::DIFFICULTY_VALUE_ID, 0x000004ec);
			WriteNBytes(response, GA_T::ACTIVE_FLAG, {0x01, 0x00, 0x79});
			// Write4B(response, GA_T::REMAINING_SECONDS, 0x00000001);
			append(response, GA_T::DATA_SET_PROFILE_COUNTS & 0xFF, GA_T::DATA_SET_PROFILE_COUNTS >> 8);
			append(response, 0x00, 0x00);        // count elements
			Write1B(response, GA_T::LOCKED_FLAG, 0x00);

		// MATCH_QUEUE_ID 4 — Sonoran Raid (large-side raid queue)
		append(response, 0x1c, 0x00);  // inner item count
			Write4B(response, GA_T::QUEUE_TYPE_VALUE_ID, 0x000005ae);
			Write4B(response, GA_T::MATCH_QUEUE_ID, 0x00000004);
			Write4B(response, GA_T::NAME_MSG_ID, 0x00008fdc); // Sonoran Raid
			Write4B(response, GA_T::DESC_MSG_ID, 0x0000e7b0);
			Write4B(response, GA_T::ICON_ID, 0x000006b4);
			Write4B(response, GA_T::PLAYER_COUNT, 0x00000000);
			Write4B(response, GA_T::MAX_PLAYERS_PER_SIDE, 0x00000015);
			Write4B(response, GA_T::MIN_PLAYERS_PER_TEAM, 0x00000000);
			Write4B(response, GA_T::MAX_PLAYERS_PER_TEAM, 0x00000015);
			Write4B(response, GA_T::INSTANCE_COUNT, 0x00000000);
			Write4B(response, GA_T::LEVEL_MIN, 0x00000005);
			Write4B(response, GA_T::LEVEL_MAX, 0x0000003c);
			Write4B(response, GA_T::TAB, 0x000000e7);
			Write4B(response, GA_T::MAP_X, 0x00);
			Write4B(response, GA_T::MAP_Y, 0x00);
			WriteNBytes(response, GA_T::MAP_ACTIVE_FLAG, {0x01, 0x00, 0x79});
			Write4B(response, GA_T::MAP_ICON_TEXTURE_RES_ID, 0x00001406);
			Write4B(response, GA_T::VIDEO_RES_ID, 0x00000000);
			Write4B(response, GA_T::LOCATION_VALUE_ID, 0x00000000);
			WriteNBytes(response, GA_T::DOUBLE_AGENT_FLAG, {0x01, 0x00, 0x6e});
			Write4B(response, GA_T::SYS_SITE_ID, 0x00000000);
			Write4B(response, GA_T::SORT_ORDER, 0x00000000);
			WriteNBytes(response, GA_T::BONUS_QUEUE_FLAG, {0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
			Write4B(response, GA_T::DIFFICULTY_VALUE_ID, 0x000004eb);
			WriteNBytes(response, GA_T::ACTIVE_FLAG, {0x01, 0x00, 0x79});
			// Write4B(response, GA_T::REMAINING_SECONDS, 0x00000001);
			append(response, GA_T::DATA_SET_PROFILE_COUNTS & 0xFF, GA_T::DATA_SET_PROFILE_COUNTS >> 8);
			append(response, 0x00, 0x00);        // count elements
			Write1B(response, GA_T::LOCKED_FLAG, 0x00);
#endif
}

void TcpSession::send_character_inventory_response(int nPawnId) {
	// Stub — no active callers. Reimplement from ga_character_devices if needed.
	Logger::Log("tcp", "[TCP] send_character_inventory_response: STUB (no-op) pawnId=%d\n", nPawnId);
}

void TcpSession::send_inventory_response(int nPawnId, int64_t character_id) {
	// `item_profile_id_` tracks the active loadout slot — drives which rows
	// land in the equipped pass (the rest go to the bag pass).
	auto devices = PlayerSessionStore::GetDevicesForCharacter(
		character_id, (int)item_profile_id_);

	// Ships TWO blocks of records over SEND_INVENTORY (0x0182):
	//   1. Currently-equipped devices for `character_id`, with
	//      LOCATION_VALUE_ID=369 (EQUIPPED), DEVICE_ID=<inv_id> (= the
	//      backing pawn device's instance id), EQUIPPED_SLOT_VALUE_ID=<svid>,
	//      ACTIVE_FLAG=T.
	//   2. The rest of the account-scoped inventory pool visible to this
	//      character's class profile, with LOCATION_VALUE_ID=370 (ON_HAND),
	//      DEVICE_ID=0, EQUIPPED_SLOT_VALUE_ID=0, ACTIVE_FLAG=F.
	//
	// The DEVICE_ID field is the gate that decides whether the client tries
	// to bind this inventory record to a live actor on the pawn. The receiver
	// path (CGameClient::SendInventory @ 0x109ddb40) at the bottom of its
	// per-record loop scans the inventory manager's item array and runs
	//
	//     if (FUN_10a12f80(item) > 0 && FUN_10a14a50(item) == 0)
	//         debugf("Resubmitting an inventory item that could not find its device");
	//
	// FUN_10a12f80 is literally `return *(item + 0xb4);` and the value at
	// +0xb4 is written by FUN_10a12f90 from the marshal DEVICE_ID (0x0206).
	// FUN_10a14a50 iterates all actors and matches *(actor + 0x220) ==
	// *(item + 0xb4). For bag items there's no backing actor, so we send
	// DEVICE_ID=0 → +0xb4=0 → the gate skips the item entirely.
	//
	// LOCATION_VALUE_ID (marshal 0x0310) defaults to 0x172 (= 370 = ON_HAND)
	// on the client side when omitted or zero — see FUN_10a12340. The 369
	// constant in the equipped block above is the semantic mark; the actual
	// don't-resubmit knob is DEVICE_ID.
	//
	// Earlier attempt that triggered the every-frame resubmit loop sent the
	// bag pool with LOCATION_VALUE_ID=369 and DEVICE_ID=<inv_id>, which made
	// the client believe each bag item was currently equipped — the recovery
	// scan then resubmitted them all back to the server forever.

	const auto charInfo = PlayerSessionStore::GetCharacterById(character_id);
	if (!charInfo) {
		Logger::Log("tcp",
			"[TCP] send_inventory_response: GetCharacterById(%lld) returned null — skipping\n",
			character_id);
		return;
	}
	const int64_t user_id    = charInfo->user_id;
	const uint32_t profile   = charInfo->profile_id;

	if (devices.empty()) {
		Logger::Log("tcp", "[TCP] send_inventory_response: no equipped devices for charId=%lld pawnId=%d (will still ship bag pool)\n",
			character_id, nPawnId);
	}

	// Bag pool first (we need its size to write the outer DATA_SET count
	// before any record bodies). Filter out anything already covered by the
	// equipped pass — same item shipped twice would be a wasted record.
	std::set<int> equipped_inv_ids;
	for (const auto& d : devices) equipped_inv_ids.insert(d.inventory_id);
	const auto bag_all = PlayerSessionStore::GetInventoryForUser(user_id, profile);
	std::vector<InventoryRow> bag;
	bag.reserve(bag_all.size());
	for (const auto& row : bag_all) {
		if (equipped_inv_ids.count(row.inventory_id)) continue;
		bag.push_back(row);
	}

	// Crafting components ride the same packet. They MUST be here: the client
	// computes Collect (1429) quest progress by summing nInstanceCount over its
	// own inventory map (FUN_10a16310), so a component that isn't a real
	// inventory record leaves the quest log stuck at 0 forever.
	//
	// The matching half is r_ItemCount — the DLL's stamp sites count
	// ga_user_components too, and live drops restate it via the set_item_count
	// action. Ship records here without that and IsValid() fails, blanking
	// every equip slot (reference_equip_screen_is_valid_gate.md).
	const auto components = Database::GetAllComponents(user_id);

	const size_t equipped_count  = devices.size();
	const size_t bag_count       = bag.size();
	const size_t component_count = components.size();
	const size_t total_records   = equipped_count + bag_count + component_count;

	Logger::Log("tcp",
		"[TCP] send_inventory_response: charId=%lld pawnId=%d equipped=%zu bag=%zu components=%zu (bundled into one SEND_INVENTORY)\n",
		character_id, nPawnId, equipped_count, bag_count, component_count);

	// Ledger line on the same channel as every r_ItemCount stamp: this total is
	// exactly how many entries the client's map should end up with, so a stamp
	// that disagrees with the nearest preceding line here is the desync.
	Logger::Log("loot",
		"[Loot] shipped inventory: char=%lld equipped=%zu bag=%zu components=%zu total=%zu\n",
		(long long)character_id, equipped_count, bag_count, component_count, total_records);

	if (total_records == 0) return;

	std::vector<uint8_t> response;

	append(response, GA_U::SEND_INVENTORY & 0xFF, GA_U::SEND_INVENTORY >> 8);
	append(response, 0x02, 0x00);   // 2 top-level fields: PAWN_ID + DATA_SET

	Write4B(response, GA_T::PAWN_ID, nPawnId);

	append(response, GA_T::DATA_SET & 0xFF, GA_T::DATA_SET >> 8);
	append(response, (uint8_t)(total_records & 0xFF), (uint8_t)(total_records >> 8));

	// --- Equipped block. 14 fields per record (12 scalars + 2 nested data_sets).
	//
	// nBlueprintId gates m_pAmBlueprint on the client (FUN_10a12740 sets it
	// from this field). The mod-letter [...] suffix is rendered only when
	// m_pAmBlueprint is non-null, so for any item carrying rolled mods we
	// must send a real blueprint_id whose created_item_id matches this
	// device. Items with no mods send 0 (no fake blueprint, no suffix).
	// When d.oc is set, picks a blueprint with override_name_msg_id != 0
	// so the client renders the "OC" name suffix.
	//
	// v76: cosmetic rows (item_id > 0, device_id = 0) marshal as their
	// item_id and ship DEVICE_ID=0 so the client's FUN_10a12f80 recovery
	// scan doesn't try to bind them to a live actor (cosmetics have no
	// ATgDevice). BLUEPRINT_ID stays 0 for cosmetics (no rolled mods).
	//
	// Armor rows have the same shape as cosmetics (item_id > 0, device_id =
	// 0, no backing actor) but DO carry mods — so they need a non-zero
	// BLUEPRINT_ID to make the client's FUN_10a13820 mod-application path
	// apply the rolled effects. Discriminator: armor has mods, cosmetics
	// don't. Universal blueprint works because the client only nullity-
	// checks the resolved blueprint pointer — the rendered `[…]` letters
	// come from each effect's `prop.ui_code`, not from blueprint metadata.
	//
	// Slot 14 RestDevice is not cosmetic. R self-heal needs DEVICE_ID to
	// point at the live ATgDevice inventory id; sending 0 makes R no-op.
	for (const auto& d : devices) {
		const bool itemRow       = d.item_id > 0;
		const bool isArmor       = itemRow && !d.mods.empty();
		const int consumableItem = itemRow ? 0 : PlayerSessionStore::GetConsumableItemIdForDevice(d.device_id);
		const int marshalItemId  = itemRow ? d.item_id : (consumableItem ? consumableItem : d.device_id);
		const int marshalDeviceField = itemRow ? 0 : d.inventory_id;
		const int blueprintId    =
			isArmor                    ? ArmorLoadouts::kUniversalArmorBlueprintId :
			(itemRow || d.mods.empty()) ? 0
			                            : PlayerSessionStore::GetBlueprintIdForDevice(d.device_id, d.oc);

		append(response, 0x0E, 0x00);   // 14 fields

		Write4B(response, GA_T::INV_REPLICATION_STATE, 0x1);
		Write4B(response, GA_T::ITEM_ID, marshalItemId);
		Write4B(response, GA_T::INVENTORY_ID, d.inventory_id);
		Write4B(response, GA_T::BLUEPRINT_ID, blueprintId);
		Write4B(response, GA_T::CRAFTED_QUALITY_VALUE_ID, d.quality);
		Write4B(response, GA_T::DURABILITY, 100);
		WriteDouble(response, GA_T::ACQUIRE_DATETIME, 1700000000.0);
		WriteString(response, GA_T::BOUND_FLAG, "T");
		Write4B(response, GA_T::LOCATION_VALUE_ID, 369);
		Write4B(response, GA_T::INSTANCE_COUNT, 0x1);
		WriteString(response, GA_T::ACTIVE_FLAG, "T");
		Write4B(response, GA_T::DEVICE_ID, marshalDeviceField);

		// DATA_SET_INVENTORY_STATE: {INVENTORY_ID, EFFECT_GROUP_ID} pairs for
		// rolled mods only. Client FUN_10a13820 @ 0x10a13820 appends matching
		// rows into the inventory object's effect-group list, driving the
		// `[...]` suffix in the UI. Built-in equip / fire-mode effects are
		// NOT shipped here — they come from the client's own asm.dat (via
		// Device.m_EquipEffect / m_pFireModeSetup). Mixing them in leaks
		// built-in props into the suffix.
		std::vector<int> effectGroups = d.mods;
		if (effectGroups.empty()) effectGroups.push_back(0); // preserve 1-row shape

		append(response, GA_T::DATA_SET_INVENTORY_STATE & 0xFF, GA_T::DATA_SET_INVENTORY_STATE >> 8);
		append(response, (uint8_t)(effectGroups.size() & 0xFF), (uint8_t)(effectGroups.size() >> 8));
		for (int egid : effectGroups) {
			append(response, 0x02, 0x00);
			Write4B(response, GA_T::INVENTORY_ID, d.inventory_id);
			Write4B(response, GA_T::EFFECT_GROUP_ID, egid);
		}

		// DATA_SET_CHARACTER_PROFILES: one row per build profile (1..5) with
		// the same EQUIPPED_SLOT_VALUE_ID. Each row populates one of the five
		// `invObj+0x68..+0x78` slot-table entries on the client. The equip-
		// screen UI's FixupWidgets path requires EVERY profile entry to be
		// non-zero — if ANY profile has 0, the slot renders blank for all
		// profiles (see reference_equip_screen_is_valid_gate.md).
		append(response, GA_T::DATA_SET_CHARACTER_PROFILES & 0xFF, GA_T::DATA_SET_CHARACTER_PROFILES >> 8);
		append(response, 0x05, 0x00);
		for (int profileId = 1; profileId <= 5; ++profileId) {
			append(response, 0x04, 0x00);
			Write4B(response, GA_T::CHARACTER_ID, 0);
			Write4B(response, GA_T::INVENTORY_ID, d.inventory_id);
			Write4B(response, GA_T::PROFILE_ID, (uint32_t)profileId);
			Write4B(response, GA_T::EQUIPPED_SLOT_VALUE_ID, d.slot_value_id);
		}
	}

	// --- Bag block. 13 fields per record (12 scalars + 1 nested data_set —
	// no DATA_SET_CHARACTER_PROFILES because bag items aren't bound to a
	// slot). LOCATION_VALUE_ID=370 (ON_HAND), DEVICE_ID=0, ACTIVE_FLAG=F.
	// See top-of-function comment for why DEVICE_ID=0 is the don't-resubmit
	// gate.
	for (const auto& row : bag) {
		AppendBagRecord(response, row);
	}

	// --- Component block. Same 13-field bag shape; INSTANCE_COUNT carries the
	// stack size (what the client sums for Collect progress) and the inventory
	// id is synthesised — components live in ga_user_components, not
	// ga_players_inventory, so they have no row id to borrow.
	for (const auto& comp : components) {
		AppendComponentRecord(response, comp);
	}

	send_response(response);
}

// One SEND_INVENTORY record for a component stack. Shared by the full push and
// the incremental drop update so the two can never drift apart.
void TcpSession::AppendComponentRecord(std::vector<uint8_t>& response,
                                       const Database::ComponentRow& comp) {
	const uint32_t synthetic_inv_id = kComponentInventoryIdBase + (uint32_t)comp.item_id;

	append(response, 0x0D, 0x00);   // 13 fields

	Write4B(response, GA_T::INV_REPLICATION_STATE, 0x1);
	Write4B(response, GA_T::ITEM_ID, comp.item_id);
	Write4B(response, GA_T::INVENTORY_ID, synthetic_inv_id);
	Write4B(response, GA_T::BLUEPRINT_ID, 0);
	Write4B(response, GA_T::CRAFTED_QUALITY_VALUE_ID, comp.quality_value_id);
	Write4B(response, GA_T::DURABILITY, 100);
	WriteDouble(response, GA_T::ACQUIRE_DATETIME, 1700000000.0);
	WriteString(response, GA_T::BOUND_FLAG, "T");
	Write4B(response, GA_T::LOCATION_VALUE_ID, 370);   // ON_HAND
	Write4B(response, GA_T::INSTANCE_COUNT, (uint32_t)comp.quantity);
	WriteString(response, GA_T::ACTIVE_FLAG, "F");
	// DEVICE_ID 0 — components have no ATgDevice, so the client's recovery scan
	// must not try to bind one (same reason cosmetics send 0). It also keeps
	// them out of the resubmit path that re-resolves the in-hand weapon.
	Write4B(response, GA_T::DEVICE_ID, 0);

	append(response, GA_T::DATA_SET_INVENTORY_STATE & 0xFF, GA_T::DATA_SET_INVENTORY_STATE >> 8);
	append(response, 0x01, 0x00);
		append(response, 0x02, 0x00);
		Write4B(response, GA_T::INVENTORY_ID, synthetic_inv_id);
		Write4B(response, GA_T::EFFECT_GROUP_ID, 0);
}

// One bag-form record. LOCATION_VALUE_ID=370 (ON_HAND), DEVICE_ID=0,
// ACTIVE_FLAG=F and no DATA_SET_CHARACTER_PROFILES (not bound to a slot).
void TcpSession::AppendBagRecord(std::vector<uint8_t>& response, const InventoryRow& row) {
	const bool   rowIsItem     = row.item_id > 0;
	const bool   rowIsArmor    = rowIsItem && !row.mods.empty();
	const int    consumableItem = rowIsItem ? 0 : PlayerSessionStore::GetConsumableItemIdForDevice(row.device_id);
	const int    marshalItemId = rowIsItem ? row.item_id : (consumableItem ? consumableItem : row.device_id);
	const int    blueprintId   =
		rowIsArmor                    ? ArmorLoadouts::kUniversalArmorBlueprintId :
		(rowIsItem || row.mods.empty()) ? 0
		                                : PlayerSessionStore::GetBlueprintIdForDevice(row.device_id, row.oc);

	append(response, 0x0D, 0x00);   // 13 fields

	Write4B(response, GA_T::INV_REPLICATION_STATE, 0x1);
	Write4B(response, GA_T::ITEM_ID, marshalItemId);
	Write4B(response, GA_T::INVENTORY_ID, row.inventory_id);
	Write4B(response, GA_T::BLUEPRINT_ID, blueprintId);
	Write4B(response, GA_T::CRAFTED_QUALITY_VALUE_ID, row.quality);
	Write4B(response, GA_T::DURABILITY, 100);
	WriteDouble(response, GA_T::ACQUIRE_DATETIME, 1700000000.0);
	WriteString(response, GA_T::BOUND_FLAG, "T");
	Write4B(response, GA_T::LOCATION_VALUE_ID, 370);   // ON_HAND
	Write4B(response, GA_T::INSTANCE_COUNT, 0x1);
	WriteString(response, GA_T::ACTIVE_FLAG, "F");
	Write4B(response, GA_T::DEVICE_ID, 0);

	std::vector<int> effectGroups = row.mods;
	if (effectGroups.empty()) effectGroups.push_back(0);

	append(response, GA_T::DATA_SET_INVENTORY_STATE & 0xFF, GA_T::DATA_SET_INVENTORY_STATE >> 8);
	append(response, (uint8_t)(effectGroups.size() & 0xFF), (uint8_t)(effectGroups.size() >> 8));
	for (int egid : effectGroups) {
		append(response, 0x02, 0x00);
		Write4B(response, GA_T::INVENTORY_ID, row.inventory_id);
		Write4B(response, GA_T::EFFECT_GROUP_ID, egid);
	}
}

void TcpSession::send_inventory_record_to_bag(int nPawnId, int64_t character_id, int inventory_id) {
	const auto charInfo = PlayerSessionStore::GetCharacterById(character_id);
	if (!charInfo) return;
	const auto bag = PlayerSessionStore::GetInventoryForUser(charInfo->user_id, charInfo->profile_id);
	const InventoryRow* found = nullptr;
	for (const auto& row : bag) {
		if (row.inventory_id == inventory_id) { found = &row; break; }
	}
	if (!found) {
		Logger::Log("tcp", "[TCP] send_inventory_record_to_bag: inv=%d not in pool for char=%lld\n",
			inventory_id, (long long)character_id);
		return;
	}

	std::vector<uint8_t> response;
	append(response, GA_U::SEND_INVENTORY & 0xFF, GA_U::SEND_INVENTORY >> 8);
	append(response, 0x02, 0x00);   // PAWN_ID + DATA_SET
	Write4B(response, GA_T::PAWN_ID, nPawnId);
	append(response, GA_T::DATA_SET & 0xFF, GA_T::DATA_SET >> 8);
	append(response, 0x02, 0x00);   // 2 records
	// Delete first: an update alone would keep the stale per-profile slot
	// binding (see send_inventory_clear).
	append(response, 0x02, 0x00);
	Write4B(response, GA_T::INV_REPLICATION_STATE, 0x2);
	Write4B(response, GA_T::INVENTORY_ID, inventory_id);
	AppendBagRecord(response, *found);
	send_response(response);
	Logger::Log("tcp", "[TCP] send_inventory_record_to_bag: char=%lld pawnId=%d inv=%d\n",
		(long long)character_id, nPawnId, inventory_id);
}

void TcpSession::send_inventory_clear(int nPawnId, int64_t character_id) {
	// Resolve user + class profile so we hit the same pool send_inventory_response does.
	const auto charInfo = PlayerSessionStore::GetCharacterById(character_id);
	if (!charInfo) return;
	const auto bag = PlayerSessionStore::GetInventoryForUser(charInfo->user_id, charInfo->profile_id);
	if (bag.empty()) return;

	// One STATE=2 record per invId, all bundled in a single SEND_INVENTORY.
	// Per-record body is tiny (2 fields = 12 bytes) so the bundled payload
	// for a fully-stocked account fits well under any reasonable cap; the
	// chunked-marker framing in send_response handles overflow if it ever
	// matters.
	const size_t count = bag.size();

	std::vector<uint8_t> response;
	append(response, GA_U::SEND_INVENTORY & 0xFF, GA_U::SEND_INVENTORY >> 8);
	append(response, 0x02, 0x00);   // PAWN_ID + DATA_SET
	Write4B(response, GA_T::PAWN_ID, nPawnId);
	append(response, GA_T::DATA_SET & 0xFF, GA_T::DATA_SET >> 8);
	append(response, (uint8_t)(count & 0xFF), (uint8_t)(count >> 8));
	for (const auto& row : bag) {
		append(response, 0x02, 0x00);  // 2 fields per record
		Write4B(response, GA_T::INV_REPLICATION_STATE, 0x2);  // delete
		Write4B(response, GA_T::INVENTORY_ID, row.inventory_id);
	}
	send_response(response);

	Logger::Log("tcp",
		"[TCP] send_inventory_clear: charId=%lld pawnId=%d wiped=%zu entries (STATE=2 delete pass)\n",
		character_id, nPawnId, count);
}

void TcpSession::send_loadout_inventory_response(int nPawnId, const std::vector<LoadoutItem>& items) {
    if (items.empty()) {
        Logger::Log("tcp", "[TCP] send_loadout_inventory_response: empty loadout for pawnId=%d\n", nPawnId);
        return;
    }
    Logger::Log("tcp",
        "[TCP] send_loadout_inventory_response: %zu items for pawnId=%d (bundled into one SEND_INVENTORY)\n",
        items.size(), nPawnId);

    // Same per-record wire format as send_inventory_response, minus the DB
    // lookup. BLUEPRINT_ID is 0 (no rolled mods on bot devices, so no [...]
    // suffix needed). DATA_SET_INVENTORY_STATE carries a single placeholder
    // row with EFFECT_GROUP_ID=0 to preserve the 1-row shape — harmless when
    // BLUEPRINT_ID=0 (parser skips mod application).
    std::vector<uint8_t> response;

    append(response, GA_U::SEND_INVENTORY & 0xFF, GA_U::SEND_INVENTORY >> 8);
    append(response, 0x02, 0x00);   // 2 top-level fields: PAWN_ID + DATA_SET

    Write4B(response, GA_T::PAWN_ID, nPawnId);

    append(response, GA_T::DATA_SET & 0xFF, GA_T::DATA_SET >> 8);
    append(response, (uint8_t)(items.size() & 0xFF), (uint8_t)(items.size() >> 8));

    for (const auto& d : items) {
        append(response, 0x0E, 0x00);   // 14 fields per record

        Write4B(response, GA_T::INV_REPLICATION_STATE, 0x1);
        Write4B(response, GA_T::ITEM_ID, d.device_id);
        Write4B(response, GA_T::INVENTORY_ID, d.inventory_id);
        Write4B(response, GA_T::BLUEPRINT_ID, 0);
        Write4B(response, GA_T::CRAFTED_QUALITY_VALUE_ID, d.quality);
        Write4B(response, GA_T::DURABILITY, 100);
        WriteDouble(response, GA_T::ACQUIRE_DATETIME, 1700000000.0);
        WriteString(response, GA_T::BOUND_FLAG, "T");
        Write4B(response, GA_T::LOCATION_VALUE_ID, 369);
        Write4B(response, GA_T::INSTANCE_COUNT, 0x1);
        WriteString(response, GA_T::ACTIVE_FLAG, "T");
        Write4B(response, GA_T::DEVICE_ID, d.inventory_id);

        append(response, GA_T::DATA_SET_INVENTORY_STATE & 0xFF, GA_T::DATA_SET_INVENTORY_STATE >> 8);
        append(response, 0x01, 0x00);
        append(response, 0x02, 0x00);
        Write4B(response, GA_T::INVENTORY_ID, d.inventory_id);
        Write4B(response, GA_T::EFFECT_GROUP_ID, 0);

        append(response, GA_T::DATA_SET_CHARACTER_PROFILES & 0xFF, GA_T::DATA_SET_CHARACTER_PROFILES >> 8);
        append(response, 0x01, 0x00);
        append(response, 0x04, 0x00);
        Write4B(response, GA_T::CHARACTER_ID, 0);
        Write4B(response, GA_T::INVENTORY_ID, d.inventory_id);
        Write4B(response, GA_T::PROFILE_ID, 0x1);
        Write4B(response, GA_T::EQUIPPED_SLOT_VALUE_ID, d.slot_value_id);
    }

    send_response(response);
}

void TcpSession::send_beacon_pickup_response(int nPawnId, int nDeviceId, int nInventoryId, int nEquipSlotValueId, int nItemProfileId) {
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::SEND_INVENTORY;
	uint16_t item_count = 2;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	Write4B(response, GA_T::PAWN_ID, nPawnId);

	append(response, GA_T::DATA_SET & 0xFF, GA_T::DATA_SET >> 8);
	append(response, 0x01, 0x00);  // 1 item in DATA_SET

		append(response, 0x0E, 0x00);  // 14 fields per item

		Write4B(response, GA_T::INV_REPLICATION_STATE, 0x1);
		Write4B(response, GA_T::ITEM_ID, nDeviceId);
		Write4B(response, GA_T::INVENTORY_ID, nInventoryId);
		Write4B(response, GA_T::BLUEPRINT_ID, 0);
		Write4B(response, GA_T::CRAFTED_QUALITY_VALUE_ID, 1162);
		Write4B(response, GA_T::DURABILITY, 100);
		WriteDouble(response, GA_T::ACQUIRE_DATETIME, 1700000000.0);
		WriteString(response, GA_T::BOUND_FLAG, "T");
		Write4B(response, GA_T::LOCATION_VALUE_ID, 369);
		Write4B(response, GA_T::INSTANCE_COUNT, 0x1);
		WriteString(response, GA_T::ACTIVE_FLAG, "T");
		Write4B(response, GA_T::DEVICE_ID, nInventoryId);

		append(response, GA_T::DATA_SET_INVENTORY_STATE & 0xFF, GA_T::DATA_SET_INVENTORY_STATE >> 8);
		append(response, 0x01, 0x00);
			append(response, 0x02, 0x00);
			Write4B(response, GA_T::INVENTORY_ID, nInventoryId);
			Write4B(response, GA_T::EFFECT_GROUP_ID, 0);

		// One row per profile (1..5) with the SAME EQUIPPED_SLOT_VALUE_ID —
		// the FixupWidgets gate (see send_inventory_response) requires all 5
		// non-zero or the slot widget renders blank. A picked-up beacon is
		// bound to the PAWN, not to a loadout profile — same SVID on every
		// profile is the desired pawn-scoped behavior anyway.
		(void)nItemProfileId;  // no longer needed — kept in signature for the IPC carry
		append(response, GA_T::DATA_SET_CHARACTER_PROFILES & 0xFF, GA_T::DATA_SET_CHARACTER_PROFILES >> 8);
		append(response, 0x05, 0x00);
			for (int p = 1; p <= 5; ++p) {
				append(response, 0x04, 0x00);
				Write4B(response, GA_T::CHARACTER_ID, 0);
				Write4B(response, GA_T::INVENTORY_ID, nInventoryId);
				Write4B(response, GA_T::PROFILE_ID, (uint32_t)p);
				Write4B(response, GA_T::EQUIPPED_SLOT_VALUE_ID, (uint32_t)nEquipSlotValueId);
			}

	send_response(response);
}

void TcpSession::send_beacon_remove_response(int nPawnId, int nInventoryId) {
	std::vector<uint8_t> response;

	append(response, GA_U::SEND_INVENTORY & 0xFF, GA_U::SEND_INVENTORY >> 8);
	append(response, 0x02, 0x00);  // 2 top-level items: PAWN_ID + DATA_SET

	Write4B(response, GA_T::PAWN_ID, nPawnId);

	append(response, GA_T::DATA_SET & 0xFF, GA_T::DATA_SET >> 8);
	append(response, 0x01, 0x00);  // 1 item in DATA_SET
		append(response, 0x02, 0x00);  // 2 fields
		Write4B(response, GA_T::INV_REPLICATION_STATE, 0x2);  // 2 = deleted
		Write4B(response, GA_T::INVENTORY_ID, nInventoryId);

	send_response(response);
}

void TcpSession::send_quest_accept_response(int nQuestId) {
	std::vector<uint8_t> response;

	append(response, GA_U::QUEST_UPDATE & 0xFF, GA_U::QUEST_UPDATE >> 8);
	append(response, 0x01, 0x00);  // 1 top-level item: DATA_SET_QUESTS

	append(response, GA_T::DATA_SET_QUESTS & 0xFF, GA_T::DATA_SET_QUESTS >> 8);
	append(response, 0x01, 0x00);  // 1 quest entry
		append(response, 0x02, 0x00);  // 2 fields: QUEST_ID + ACCEPT_FLAG
		Write4B(response, GA_T::QUEST_ID, nQuestId);
		Write1B(response, GA_T::ACCEPT_FLAG, 0x01);

	send_response(response);
}

void TcpSession::send_quest_complete_response(int nQuestId) {
	std::vector<uint8_t> response;

	// Current time as a non-zero 64-bit timestamp — triggers the complete branch in LoadQuests.
	uint64_t ts = static_cast<uint64_t>(
		std::chrono::duration_cast<std::chrono::seconds>(
			std::chrono::system_clock::now().time_since_epoch()).count());

	append(response, GA_U::QUEST_UPDATE & 0xFF, GA_U::QUEST_UPDATE >> 8);
	append(response, 0x01, 0x00);  // 1 top-level item: DATA_SET_QUESTS

	append(response, GA_T::DATA_SET_QUESTS & 0xFF, GA_T::DATA_SET_QUESTS >> 8);
	append(response, 0x01, 0x00);  // 1 quest entry
		append(response, 0x03, 0x00);  // 3 fields: QUEST_ID + COMPLETED_DATETIME + COMPLETE_FLAG
		Write4B(response, GA_T::QUEST_ID, nQuestId);
		// COMPLETED_DATETIME (0x00D8): 8-byte value — non-zero triggers completion branch
		append(response, GA_T::COMPLETED_DATETIME & 0xFF, GA_T::COMPLETED_DATETIME >> 8);
		for (int i = 0; i < 8; i++) append(response, static_cast<uint8_t>((ts >> (i * 8)) & 0xFF));
		Write1B(response, GA_T::COMPLETE_FLAG, 0x01);

	send_response(response);
}

void TcpSession::send_quest_abandon_response(int nQuestId) {
	std::vector<uint8_t> response;

	append(response, GA_U::QUEST_UPDATE & 0xFF, GA_U::QUEST_UPDATE >> 8);
	append(response, 0x01, 0x00);  // 1 top-level item: DATA_SET_QUESTS

	append(response, GA_T::DATA_SET_QUESTS & 0xFF, GA_T::DATA_SET_QUESTS >> 8);
	append(response, 0x01, 0x00);  // 1 quest entry
		append(response, 0x02, 0x00);  // 2 fields: QUEST_ID + ABANDON_FLAG
		Write4B(response, GA_T::QUEST_ID, nQuestId);
		Write1B(response, GA_T::ABANDON_FLAG, 0x01);

	send_response(response);
}

// Push the authoritative r_ItemCount to the DLL. Absolute, never a delta —
// see the call site in credit_loot_table.
//
// user + class profile come from the CHARACTER ROW, never from session state.
// send_inventory_response builds its record set from exactly this pair
// (charInfo->user_id / charInfo->profile_id) and the DLL's three stamp sites
// read the same pair out of ga_characters — so the count and the records it has
// to match are the same expression over the same inputs, by construction.
//
// This used to read selected_profile_id_, which is set during character
// create/select and is zero or stale on any session that reached gameplay
// another way. A wrong profile here does not drift the count by one: the
// `(profile_id = 0 OR profile_id = ?)` pool term recomputes the WHOLE total,
// so the first component drop of the session — the first time this function
// ever runs — replaces a correct r_ItemCount with a badly wrong one and blanks
// the inventory instantly.
void TcpSession::sync_item_count(int64_t character_id) {
	if (session_guid_.empty() || character_id == 0) return;

	const auto charInfo = PlayerSessionStore::GetCharacterById(character_id);
	if (!charInfo) {
		Logger::Log("loot",
			"[Loot] sync_item_count char=%lld: no character row — count NOT pushed\n",
			(long long)character_id);
		return;
	}

	const int total = Database::GetExpectedItemCount(charInfo->user_id,
	                                                 (int)charInfo->profile_id);
	if (total <= 0) return;

	nlohmann::json msg;
	msg["type"]         = IpcProtocol::MSG_PLAYER_ACTION;
	msg["session_guid"] = session_guid_;
	msg["action"]       = "set_item_count";
	msg["args"]         = {{"total", total}};
	TcpSession::DeliverPlayerAction(session_guid_, msg);

	Logger::Log("loot",
		"[Loot] sync_item_count guid=%s char=%lld user=%lld profile=%d -> %d\n",
		session_guid_.c_str(), (long long)character_id,
		(long long)charInfo->user_id, (int)charInfo->profile_id, total);
}

// Re-send every component stack at its current quantity. Used after turn-in
// spends components. Updates existing entries only — a stack that hit zero is
// gone from the DB and goes out through send_component_removals instead.
void TcpSession::send_component_refresh(int nPawnId) {
	if (nPawnId == 0 || user_id_ == 0) return;

	const auto components = Database::GetAllComponents(user_id_);
	if (components.empty()) return;

	std::vector<uint8_t> response;
	append(response, GA_U::SEND_INVENTORY & 0xFF, GA_U::SEND_INVENTORY >> 8);
	append(response, 0x02, 0x00);   // PAWN_ID + DATA_SET
	Write4B(response, GA_T::PAWN_ID, nPawnId);
	append(response, GA_T::DATA_SET & 0xFF, GA_T::DATA_SET >> 8);
	append(response, (uint8_t)(components.size() & 0xFF), (uint8_t)(components.size() >> 8));
	for (const auto& c : components) AppendComponentRecord(response, c);
	send_response(response);
}

// Drop depleted component stacks from the client's inventory map.
//
// INV_REPLICATION_STATE=2 is the client's real removal path: CGameClient::
// SendInventory routes it to FUN_10a16190 → FUN_10a160e0, which erases the
// m_InventoryMap entry. Same record shape send_inventory_clear uses.
//
// The map shrinks by one per record, so the caller MUST restate r_ItemCount
// afterwards or IsValid() starts failing (blank equip screen).
void TcpSession::send_component_removals(int nPawnId, const std::vector<int>& item_ids) {
	if (nPawnId == 0 || item_ids.empty()) return;

	std::vector<uint8_t> response;
	append(response, GA_U::SEND_INVENTORY & 0xFF, GA_U::SEND_INVENTORY >> 8);
	append(response, 0x02, 0x00);   // PAWN_ID + DATA_SET
	Write4B(response, GA_T::PAWN_ID, nPawnId);
	append(response, GA_T::DATA_SET & 0xFF, GA_T::DATA_SET >> 8);
	append(response, (uint8_t)(item_ids.size() & 0xFF), (uint8_t)(item_ids.size() >> 8));
	for (int item_id : item_ids) {
		append(response, 0x02, 0x00);  // 2 fields per record
		Write4B(response, GA_T::INV_REPLICATION_STATE, 0x2);  // delete
		Write4B(response, GA_T::INVENTORY_ID,
			kComponentInventoryIdBase + (uint32_t)item_id);
	}
	send_response(response);

	Logger::Log("loot", "[Loot] component removals: pawnId=%d dropped %zu depleted stack(s)\n",
		nPawnId, item_ids.size());
}

// Roll a loot table and hand the player whatever components drop.
//
// Three things have to happen together, and all three were needed before a
// Collect quest would actually track:
//
//   1. persist the stock  (ga_user_components — per USER, shared by the
//      account's characters),
//   2. push a SEND_INVENTORY record so the component exists in the CLIENT's
//      inventory map. The client computes Collect (1429) progress itself, by
//      summing nInstanceCount over that map (FUN_10a16310 via FUN_109ac070) —
//      it ignores the COUNT in a quest progress packet for this type. No
//      record, no progress, ever.
//   3. grow r_ItemCount when the drop creates a NEW map entry, or
//      ATgInventoryManager::IsValid() fails and the equip screen goes blank.
//      A drop that only grows an existing stack must NOT bump — the entry is
//      already there and only nInstanceCount changes.
//
// No quest progress packet is sent for a component: the client notices the
// inventory record on its own and raises the "N of M" notice itself. Pushing one
// too gave two toasts per drop.
//
// Components no quest wants are still granted — they are real stock, and a later
// quest may ask for them. Non-component drops are rolled and discarded inside
// RollLootTableComponents so the odds stay faithful to the table.
void TcpSession::credit_loot_table(int loot_table_id, int64_t character_id, int pawn_id,
                                   const char* reason) {
	if (loot_table_id <= 0 || character_id == 0) return;

	// Stock is credited to the character's OWNING account, resolved from the
	// character row — the same source sync_item_count and send_inventory_response
	// use. Session state is not consulted anywhere on this path.
	const auto charInfo = PlayerSessionStore::GetCharacterById(character_id);
	if (!charInfo) return;
	const int64_t owner_user_id = charInfo->user_id;
	if (owner_user_id == 0) return;

	const auto dropped = Database::RollLootTableComponents(loot_table_id);
	if (dropped.empty()) return;

	// Roll first, but do NOT persist until we know the client can be told. A
	// grant the client never hears about leaves the DB ahead of its map, and the
	// next r_ItemCount stamp then counts a row that has no map entry — blank
	// equip screen with no event to trace it back to.
	if (pawn_id == 0) {
		Logger::Log("loot",
			"[Loot] %s table=%d char=%lld: %zu component(s) rolled but no pawn — "
			"drop DISCARDED (not persisted) so the DB can't lead the client\n",
			reason, loot_table_id, (long long)character_id, dropped.size());
		return;
	}

	const auto granted = Database::GrantComponents(owner_user_id, dropped);
	if (granted.empty()) return;

	// 2 — one incremental SEND_INVENTORY for the changed stacks. Never a
	// clear+rebuild: that re-resolves the in-hand device and drops the player
	// to melee mid-combat.
	{
		std::vector<uint8_t> response;
		append(response, GA_U::SEND_INVENTORY & 0xFF, GA_U::SEND_INVENTORY >> 8);
		append(response, 0x02, 0x00);   // PAWN_ID + DATA_SET
		Write4B(response, GA_T::PAWN_ID, pawn_id);
		append(response, GA_T::DATA_SET & 0xFF, GA_T::DATA_SET >> 8);
		append(response, (uint8_t)(granted.size() & 0xFF), (uint8_t)(granted.size() >> 8));
		for (const auto& g : granted) {
			AppendComponentRecord(response,
				Database::ComponentRow{ g.item_id, g.new_total, g.quality_value_id });
		}
		send_response(response);
	}

	// 3 — restate r_ItemCount as an ABSOLUTE total rather than nudging it by a
	// delta. A delta only has to be missed or double-applied once (a drop with
	// no pawn, a dropped IPC, two grants in one frame) for the count to drift
	// permanently and blank the equip screen. The total is recomputed from the
	// same expression the DLL's spawn / re-equip stamps use, so every send is
	// self-correcting.
	sync_item_count(character_id);

	// No quest progress packet here. The client raises its own "N of M" notice
	// off the inventory record above — pushing one as well produced two toasts
	// per drop. Kill (1428) credit still pushes its own, because nothing on the
	// client observes a kill.
	Logger::Log("loot",
		"[Loot] %s table=%d char=%lld -> %zu component stack(s) updated\n",
		reason, loot_table_id, (long long)character_id, granted.size());
}

// -components grant/take. Deliberately reuses the production helpers rather
// than reimplementing the wire format, so what this exercises is exactly what a
// drop / turn-in does.
std::string TcpSession::DeliverComponentDebug(const std::string& session_guid,
                                              int op_take, int item_id, int count) {
    std::shared_ptr<TcpSession> session;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = g_sessions_.find(session_guid);
        if (it != g_sessions_.end()) {
            session = it->second.lock();
            if (!session) g_sessions_.erase(it);
        }
    }
    if (!session) return "components: no active game session";

    const int64_t character_id = session->selected_character_id_;
    const int     pawn_id      = session->last_pawn_id_;
    if (character_id == 0) return "components: no character selected";
    if (pawn_id == 0)      return "components: no spawned pawn yet";

    const auto charInfo = PlayerSessionStore::GetCharacterById(character_id);
    if (!charInfo) return "components: no character row";
    const int64_t user_id = charInfo->user_id;

    const int before = Database::GetComponentCount(user_id, item_id);

    if (!op_take) {
        const auto granted = Database::GrantComponents(user_id, {{item_id, count}});
        if (granted.empty()) return "components: grant failed";

        std::vector<uint8_t> response;
        session->append(response, GA_U::SEND_INVENTORY & 0xFF, GA_U::SEND_INVENTORY >> 8);
        session->append(response, 0x02, 0x00);
        session->Write4B(response, GA_T::PAWN_ID, pawn_id);
        session->append(response, GA_T::DATA_SET & 0xFF, GA_T::DATA_SET >> 8);
        session->append(response, 0x01, 0x00);
        session->AppendComponentRecord(response,
            Database::ComponentRow{ granted[0].item_id, granted[0].new_total,
                                    granted[0].quality_value_id });
        session->send_response(response);
        session->sync_item_count(character_id);

        char msg[192];
        snprintf(msg, sizeof(msg),
            "components: item %d %d -> %d (%s map entry)",
            item_id, before, granted[0].new_total,
            granted[0].new_row ? "NEW" : "existing");
        return msg;
    }

    // take
    if (before <= 0) return "components: you hold none of that item";
    const int removed = Database::TakeComponents(user_id, item_id, count);
    const int after   = Database::GetComponentCount(user_id, item_id);

    if (after <= 0) {
        // Stack emptied -> the entry must leave the client's map. This is the
        // exact path a turn-in takes, and the one the desync tracks.
        session->send_component_removals(pawn_id, { item_id });
    } else {
        session->send_component_refresh(pawn_id);
    }
    session->sync_item_count(character_id);

    char msg[192];
    snprintf(msg, sizeof(msg),
        "components: item %d %d -> %d (took %d, %s)",
        item_id, before, after, removed,
        after <= 0 ? "STATE=2 removal sent" : "count updated");
    return msg;
}

// Replay the character's persisted quest state to a freshly-connected client.
//
// Nothing else does this: the control server never answers GET_ALL_QUESTS and
// friends (the client reads the quest CATALOG from its own asm.dat), so without
// this push the client's tracker starts empty every login and quest givers
// re-offer quests the character already finished.
//
// Read off LoadQuests @ 0x109ad570:
//   - A quest with a NON-ZERO COMPLETED_DATETIME goes into the completed map;
//     that map is what stops a giver re-offering it.
//   - A quest with COMPLETED_DATETIME absent/zero gets an entry in the accepted
//     map — mere presence marks it accepted, ACCEPT_FLAG only drives the toast.
//   - ACCEPT_FLAG / COMPLETE_FLAG / ABANDON_FLAG are what trigger the
//     accept/complete popups and the outbound echo marshal at the end of the
//     handler, so a silent state replay must send NONE of them.
//   - Requirement counters replay through the nested DATA_SET_QUEST_REQUIREMENTS
//     array; PROGRESS is omitted so the counts are stored without firing the
//     "N of M" toast for every requirement at login.
//
// ONE PACKET PER QUEST, deliberately: LoadQuests initialises its
// COMPLETED_DATETIME / timeframe locals ONCE before the entry loop, not per
// entry. If a completed quest and an active quest shared a packet and the
// active entry simply omitted COMPLETED_DATETIME, the stale value from the
// previous entry could still be live and the active quest would be read as
// completed. Separate packets make that impossible regardless of how the
// marshal getters behave on a missing tag.
void TcpSession::send_quest_state_sync() {
	if (selected_character_id_ == 0) return;

	const auto states = Database::GetCharacterQuestStates(selected_character_id_);
	if (states.empty()) {
		Logger::Log("quest", "[TCP] quest state sync: char=%lld has no quests\n",
			(long long)selected_character_id_);
		return;
	}

	int completed = 0, active = 0;

	for (const auto& s : states) {
		std::vector<uint8_t> response;
		append(response, GA_U::QUEST_UPDATE & 0xFF, GA_U::QUEST_UPDATE >> 8);
		append(response, 0x01, 0x00);  // 1 top-level item: DATA_SET_QUESTS

		append(response, GA_T::DATA_SET_QUESTS & 0xFF, GA_T::DATA_SET_QUESTS >> 8);
		append(response, 0x01, 0x00);  // 1 quest entry

		if (s.status == "complete") {
			// COMPLETED_DATETIME must be non-zero — it is the discriminator.
			// Fall back to "now" for legacy rows with a null completed_at,
			// otherwise the client reads the quest as still active.
			uint64_t ts = (uint64_t)s.completed_at;
			if (ts == 0) {
				ts = static_cast<uint64_t>(
					std::chrono::duration_cast<std::chrono::seconds>(
						std::chrono::system_clock::now().time_since_epoch()).count());
			}

			append(response, 0x02, 0x00);  // 2 fields: QUEST_ID + COMPLETED_DATETIME
			Write4B(response, GA_T::QUEST_ID, s.quest_id);
			append(response, GA_T::COMPLETED_DATETIME & 0xFF, GA_T::COMPLETED_DATETIME >> 8);
			for (int i = 0; i < 8; i++) append(response, static_cast<uint8_t>((ts >> (i * 8)) & 0xFF));
			completed++;
		} else {
			const auto counts = Database::GetQuestRequirementCounts(
				user_id_, selected_character_id_, s.quest_id);

			if (counts.empty()) {
				append(response, 0x01, 0x00);  // QUEST_ID only
				Write4B(response, GA_T::QUEST_ID, s.quest_id);
			} else {
				append(response, 0x02, 0x00);  // QUEST_ID + requirement array
				Write4B(response, GA_T::QUEST_ID, s.quest_id);

				append(response, GA_T::DATA_SET_QUEST_REQUIREMENTS & 0xFF,
				                 GA_T::DATA_SET_QUEST_REQUIREMENTS >> 8);
				append(response, (uint8_t)(counts.size() & 0xFF), (uint8_t)(counts.size() >> 8));
				for (const auto& c : counts) {
					append(response, 0x02, 0x00);  // 2 fields
					Write4B(response, GA_T::QUEST_REQUIREMENT_ID, c.first);
					Write4B(response, GA_T::COUNT, c.second);
				}
			}
			active++;
		}

		send_response(response);
	}

	Logger::Log("quest",
		"[TCP] quest state sync: char=%lld replayed %d completed + %d active quest(s)\n",
		(long long)selected_character_id_, completed, active);
}

// Per-requirement progress update. Shape taken from the client's QUEST_UPDATE
// handler (LoadQuests @ 0x109ad570):
//   - QUEST_ID identifies the tracked quest (created on demand if missing).
//   - QUEST_REQUIREMENT_ID + COUNT store the ABSOLUTE new count (the handler
//     assigns, it does not accumulate).
//   - PROGRESS is presence-gated: without it the count is stored silently and
//     neither the on-screen "N of M" nor the quest-log entry refreshes.
//   - COMPLETED_DATETIME must be ABSENT — any non-zero value routes the entry
//     into the quest-finished branch instead of the progress branch.
// The required total ("of 10") already lives on the client from the static
// GET_QUEST_REQUIREMENTS catalog, so only the current count travels here.
void TcpSession::send_quest_requirement_progress_response(int nQuestId, int nRequirementId,
                                                          int nCount) {
	std::vector<uint8_t> response;

	append(response, GA_U::QUEST_UPDATE & 0xFF, GA_U::QUEST_UPDATE >> 8);
	append(response, 0x01, 0x00);  // 1 top-level item: DATA_SET_QUESTS

	append(response, GA_T::DATA_SET_QUESTS & 0xFF, GA_T::DATA_SET_QUESTS >> 8);
	append(response, 0x01, 0x00);  // 1 quest entry
		append(response, 0x04, 0x00);  // 4 fields
		Write4B(response, GA_T::QUEST_ID, nQuestId);
		Write4B(response, GA_T::QUEST_REQUIREMENT_ID, nRequirementId);
		Write4B(response, GA_T::COUNT, nCount);
		Write4B(response, GA_T::PROGRESS, nCount);

	send_response(response);
}

void TcpSession::send_get_loot_table_items_by_id_filtered_response()
{
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::GET_LOOT_TABLE_ITEMS_BY_ID_FILTERED;
	uint16_t item_count = 2;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	append(response, GA_T::DATA_SET & 0xFF, GA_T::DATA_SET >> 8);
	append(response, 0x01, 0x00);        // count elements
	{
		append(response, 0x06, 0x00);  // inner item count

		Write4B(response, GA_T::LOOT_TABLE_ITEM_ID, 3470);
		Write4B(response, GA_T::ITEM_ID, 2991);
		Write4B(response, GA_T::CREATED_ITEM_ID, 2991);
		Write4B(response, GA_T::AUTO_CREATE_FLAG, 122319617);
		Write4B(response, GA_T::MAX_QUALITY_VALUE_ID, 1165);
		Write4B(response, GA_T::SORT_ORDER, 0);
	}

	append(response, GA_T::DATA_SET_PRICES & 0xFF, GA_T::DATA_SET_PRICES >> 8);
	append(response, 0x01, 0x00);        // count elements
	{
		append(response, 0x03, 0x00);  // inner item count

		Write4B(response, GA_T::LOOT_TABLE_ITEM_ID, 3470);
		Write4B(response, GA_T::CURRENT_PRICE, 0);
		Write4B(response, GA_T::CURRENCY_TYPE_VALUE_ID, 1603);
	}

	send_response(response);
}

void TcpSession::send_player_skills_response()
{
	std::vector<uint8_t> response;

	// Authoritative skill allocation for the currently-selected character.
	// Ship EVERY profile's rows (each tagged with its own profile_id) so the
	// client's skill-tree widget can re-filter against r_nItemProfileId after
	// a profile switch without needing a fresh SEND_PLAYER_SKILLS. r_nItemProfileId
	// has no UC repnotify, so on switch the widget receives no callback —
	// previously the active-only ship meant the widget saw 0 rows for the new
	// profile until a close+reopen rebuilt its bindings.
	std::vector<SkillRow> skills;
	double respecUnix = 1.0;
	if (selected_character_id_ != 0) {
		skills = PlayerSessionStore::GetAllSkillsForCharacter(selected_character_id_);
		int64_t t = PlayerSessionStore::GetLastRespecAt(selected_character_id_);
		if (t > 0) respecUnix = (double)t;
	}

	uint16_t packet_type = GA_U::SEND_PLAYER_SKILLS;
	// Top-level fields: LAST_RESPEC_DATETIME + DATA_SET_CHARACTER_SKILLS.
	uint16_t item_count = 2;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	// LAST_RESPEC_DATETIME is encoded as DATETIME (type 7 = 8 bytes / double).
	// The client parses it via CMarshal::get_datetime_2 — a 4-byte write here
	// would leak garbage into the next field.
	WriteDouble(response, GA_T::LAST_RESPEC_DATETIME, respecUnix);

	uint16_t count = (uint16_t)skills.size();
	append(response, GA_T::DATA_SET_CHARACTER_SKILLS & 0xFF, GA_T::DATA_SET_CHARACTER_SKILLS >> 8);
	append(response, count & 0xFF, count >> 8);
	for (const auto& s : skills) {
		// Client's receive-side lookup (FUN_1141f750) matches rows on THREE
		// keys: SKILL_GROUP_ID, SKILL_ID, and PROFILE_ID — matched against
		// character+0x1634 = r_nItemProfileId (NOT the class profile id).
		// Each row carries its OWN item_profile_id from the DB so all five
		// loadouts ship in one packet; the widget filters by active profile.
		append(response, 0x04, 0x00);
		Write4B(response, GA_T::SKILL_GROUP_ID,   (uint32_t)s.skill_group_id);
		Write4B(response, GA_T::SKILL_ID,         (uint32_t)s.skill_id);
		Write4B(response, GA_T::PROFILE_ID,       (uint32_t)s.item_profile_id);
		Write4B(response, GA_T::POINTS_ALLOCATED, (uint32_t)s.points);
	}

	Logger::Log("tcp", "[TCP] SEND_PLAYER_SKILLS: sent %d skills (all profiles) for charId=%lld active=%d\n",
		(int)skills.size(), (long long)selected_character_id_, (int)item_profile_id_);

	send_response(response);
}

// Rank helpers. Ranks are ordered rank_level ASC; level 0 = Leader, who always
// passes every permission check regardless of the stored bits.
namespace {
int agency_rank_level(const Database::AgencyInfo& info, int rank_id) {
	for (const auto& rk : info.ranks) if (rk.rank_id == rank_id) return rk.rank_level;
	return 9999;
}

const Database::AgencyMemberRow* agency_member_by_user(const Database::AgencyInfo& info,
                                                       int64_t user_id) {
	for (const auto& m : info.members) if (m.user_id == user_id) return &m;
	return nullptr;
}

bool agency_has_perm(const Database::AgencyInfo& info, int64_t user_id, uint32_t bit) {
	const auto* me = agency_member_by_user(info, user_id);
	if (!me) return false;
	for (const auto& rk : info.ranks) {
		if (rk.rank_id != me->rank_id) continue;
		return rk.rank_level == 0 || ((uint32_t)rk.permissions & bit) != 0;
	}
	return false;
}
}  // namespace

// Append the caller's agency as top-level TLV fields, in the exact shape the
// client's receive handler (TgAgencyData, reversed at client FUN_113cd3d0)
// consumes. The gate is ROSTER_FLAGS bit0 — WITHOUT it the client leaves
// m_bNoAgency=true and ignores the whole block. Agency/rank name is tag NAME
// (0x370), NOT AGENCY_NAME/RANK_NAME. Returns the top-level field count (0 if
// the caller has no agency).
int TcpSession::append_agency_payload(std::vector<uint8_t>& response)
{
	int64_t agency_id = Database::GetAgencyIdForUser(user_id_);
	if (agency_id == 0) return 0;

	auto info = Database::GetAgencyInfo(agency_id);
	if (!info) return 0;

	// bit0 = "core agency data present" → clears m_bNoAgency. (bit4 = inventory.)
	Write4B(response,     GA_T::ROSTER_FLAGS,             0x1);
	WriteString(response, GA_T::NAME,                     info->name);        // 0x370
	WriteString(response, GA_T::AGENCY_MOTD,              info->motd);
	WriteString(response, GA_T::AGENCY_INFORMATION,       info->information);
	WriteString(response, GA_T::RECRUITING_LISTING_TEXT,  info->recruiting_text);
	// Flags are WCHAR_STR on the wire; client GetFlag reads first char (y/Y/t/T=true).
	WriteString(response, GA_T::RECRUITING_FLAG,          info->recruiting ? "y" : "n");
	WriteString(response, GA_T::RECRUITING_SUB_ONLY_FLAG, info->sub_only ? "y" : "n");
	Write4B(response,     GA_T::AGENCY_ID,                (uint32_t)info->id);
	// PLAYER_ID at top level = the local player's member id (→ m_nLocalPlayerId,
	// drives LocalPlayerIsLeader). Must match this member's PLAYER_ID row below,
	// which carries the join-time snapshot character_id — so send the caller's
	// member-row id, NOT the character currently played. A mismatch leaves the
	// client unable to resolve the local member row (selection/permissions dead).
	const auto* self_row = agency_member_by_user(*info, user_id_);
	Write4B(response,     GA_T::PLAYER_ID,
		(uint32_t)(self_row ? self_row->character_id : selected_character_id_));
	Write4B(response,     GA_T::COUNT,                    (uint32_t)info->members.size());

	// DATA_SET_RANKS — rows: RANK_ID, RANK_LEVEL, PERMISSION_FLAGS, NAME(0x370).
	append(response, GA_T::DATA_SET_RANKS & 0xFF, GA_T::DATA_SET_RANKS >> 8);
	append(response, info->ranks.size() & 0xFF, (info->ranks.size() >> 8) & 0xFF);
	for (const auto& rk : info->ranks) {
		append(response, 0x04, 0x00);  // 4 fields
		Write4B(response,     GA_T::RANK_ID,          (uint32_t)rk.rank_id);
		Write4B(response,     GA_T::RANK_LEVEL,       (uint32_t)rk.rank_level);
		Write4B(response,     GA_T::PERMISSION_FLAGS, (uint32_t)rk.permissions);
		WriteString(response, GA_T::NAME,             rk.rank_name);
	}

	// Online members (user_id -> map + current class) in ONE query scoped to
	// this agency. The roster is polled every 2s per client, so this path stays
	// at a fixed 5 queries regardless of member count: agency id, meta, ranks,
	// members (profile_id joined in), online map.
	const std::map<int64_t, Database::OnlineAgencyMemberRow> online =
		Database::GetOnlineAgencyMembers(agency_id);

	// DATA_SET_MEMBERS — the row parser (client FUN_113ccbe0) reads, in order:
	// PLAYER_NAME 0x3C5, PLAYER_ID 0x3C3, RANK_ID 0x417, LEVEL 0x303,
	// PROFILE_ID 0x3DF, ACTIVE_FLAG 0x16, MAP_NAME_MSG_ID 0x327 (the Location
	// column), PUBLIC_COMMENT 0x3F3, OFFICER_COMMENT 0x386. It stores
	// ACTIVE_FLAG inverted (absent/false => "offline"), so online must send "y".
	append(response, GA_T::DATA_SET_MEMBERS & 0xFF, GA_T::DATA_SET_MEMBERS >> 8);
	append(response, info->members.size() & 0xFF, (info->members.size() >> 8) & 0xFF);
	for (const auto& m : info->members) {
		auto it = online.find(m.user_id);
		const bool is_online = (it != online.end());

		uint32_t map_msg_id = 0;
		if (is_online) {
			if (auto rec = MapGameInfo::LookupByName(it->second.map_name))
				map_msg_id = rec->friendly_name_msg_id;
		}
		// A map with no friendly-name msg id would localize to "Unknown" too.
		const bool send_location = (map_msg_id != 0);

		// Offline members OMIT MAP_NAME_MSG_ID: the parser only localizes the id
		// when the field is present, so leaving it out keeps
		// sMemberLocationString at its "" default (a 0 id localizes to
		// "Unknown"). Field count is per-row, so 8 vs 9 is fine.
		append(response, send_location ? 0x09 : 0x08, 0x00);
		WriteString(response, GA_T::PLAYER_NAME,     m.player_name);
		Write4B(response,     GA_T::PLAYER_ID,       (uint32_t)m.character_id);
		Write4B(response,     GA_T::RANK_ID,         (uint32_t)m.rank_id);
		// Levels aren't tracked anywhere on this server — 50 everywhere, same
		// constant GSC_CHARACTER_LIST and QUERY_PLAYERS use.
		Write4B(response,     GA_T::LEVEL,           50);
		// Class column: the character being played right now when online;
		// the join-time snapshot's class is only the offline fallback.
		Write4B(response,     GA_T::PROFILE_ID,
			is_online && it->second.profile_id != 0 ? it->second.profile_id
			                                        : m.profile_id);
		WriteString(response, GA_T::ACTIVE_FLAG,     is_online ? "y" : "n");
		if (send_location) Write4B(response, GA_T::MAP_NAME_MSG_ID, map_msg_id);
		WriteString(response, GA_T::PUBLIC_COMMENT,  m.public_comment);
		// Officer notes only go out to ranks allowed to read them — the client
		// hides the box, but don't ship the text to a client that can't show it.
		WriteString(response, GA_T::OFFICER_COMMENT,
			agency_has_perm(*info, user_id_, Database::AGENCY_PERM_VIEW_OFFICER_MSG)
				? m.officer_comment : std::string());
	}

	// ROSTER_FLAGS, NAME, MOTD, INFORMATION, RECRUITING_TEXT, RECRUITING_FLAG,
	// SUB_ONLY, AGENCY_ID, PLAYER_ID, COUNT, DATA_SET_RANKS, DATA_SET_MEMBERS.
	return 12;
}

void TcpSession::send_agency_get_roster_response()
{
	std::vector<uint8_t> payload;
	int fields = append_agency_payload(payload);

	std::vector<uint8_t> response;
	uint16_t packet_type = GA_U::AGENCY_GET_ROSTER;

	if (fields == 0) {
		// "You are not in an agency." MSG_ID==0x37B9 makes the receiver set
		// m_bNoAgency + ClearData — needed to reset the UI after a disband
		// (the creation menu shows again). Harmless before first create too.
		uint16_t item_count = 1;
		append(response, packet_type & 0xFF, packet_type >> 8);
		append(response, item_count & 0xFF, item_count >> 8);
		Write4B(response, GA_T::MSG_ID, 0x37B9);
		send_response(response);
		return;
	}

	uint16_t item_count = (uint16_t)fields;
	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);
	WriteNBytesRaw(response, payload);

	send_response(response);
}

void TcpSession::handle_agency_disband()
{
	int64_t agency_id = Database::GetAgencyIdForUser(user_id_);
	if (agency_id == 0) { send_agency_get_roster_response(); return; }

	auto agency = Database::GetAgencyInfo(agency_id);
	if (!agency) return;
	// Non-leader: this is a plain LEAVE — drop just my member row. (Only the
	// leader's "remove last member" confirms as a disband.)
	if (agency->leader_user_id != user_id_) {
		Logger::Log("agency", "[TCP] AGENCY leave: user %lld leaving agency %lld\n",
			(long long)user_id_, (long long)agency_id);
		Database::RemoveAgencyMember(agency_id, user_id_);
		// Announced after the delete so the leaver isn't in the audience.
		ChatSession::AgencyMessage(agency_id, player_name + " has left the agency.");
		// Alliance tab needs the explicit reset too — it only refreshes while open.
		send_agency_get_roster_response();
		send_alliance_member_list_response();
		return;
	}

	// Everyone else loses their agency too — collect them before the delete so
	// their panels can be reset without waiting for a relog.
	std::vector<int64_t> others;
	for (const auto& m : agency->members) {
		if (m.user_id != user_id_) others.push_back(m.user_id);
	}

	Database::DisbandAgency(agency_id);
	// Reset both panels: no-agency roster + no-alliance member list.
	send_agency_get_roster_response();
	send_alliance_member_list_response();
	for (int64_t uid : others) DeliverAgencyRefresh(uid);
}

void TcpSession::handle_agency_create(const PacketView& pkt)
{
	std::string name = pkt.ReadString(GA_T::AGENCY_NAME).value_or("");
	float r = pkt.ReadFloat(GA_T::LINEAR_COLOR_R).value_or(0.0f);
	float g = pkt.ReadFloat(GA_T::LINEAR_COLOR_G).value_or(0.0f);
	float b = pkt.ReadFloat(GA_T::LINEAR_COLOR_B).value_or(0.0f);

	Logger::Log("agency", "[TCP] AGENCY_CREATE name='%s' color=(%.3f,%.3f,%.3f) user=%lld\n",
		name.c_str(), r, g, b, (long long)user_id_);

	if (name.empty() || user_id_ <= 0) return;

	int64_t agency_id = Database::CreateAgency(
		name, r, g, b, user_id_, selected_character_id_, player_name);
	if (agency_id == 0) {
		Logger::Log("agency", "[TCP] AGENCY_CREATE rejected (dup name or already in agency)\n");
		return;  // ponytail: no error-reply reversed yet; client stays on the
		         // creation panel. Add AGENCY_CREATE error path when observed.
	}

	// Push the agency data as a roster response so the client's TgAgencyData
	// receiver clears m_bNoAgency and the UI leaves the creation panel. The
	// menu's own 2s roster poll is the backup path.
	send_agency_get_roster_response();
}

// AGENCY_INVITE (0xB5) — invite a player by name, same shape as ALLIANCE_INVITE.
// Target must be online (the popup is a live push); pending state drives accept.
void TcpSession::handle_agency_invite(const PacketView& pkt)
{
	std::string target_name = pkt.ReadString(GA_T::PLAYER_NAME).value_or("");
	Logger::Log("agency", "[TCP] AGENCY_INVITE target='%s' user=%lld\n",
		target_name.c_str(), (long long)user_id_);
	if (target_name.empty() || user_id_ <= 0) return;

	int64_t my_agency = Database::GetAgencyIdForUser(user_id_);
	if (my_agency == 0) { send_agency_message(14265, target_name); return; }
	auto agency = Database::GetAgencyInfo(my_agency);
	if (!agency) return;
	if (!agency_has_perm(*agency, user_id_, Database::AGENCY_PERM_INVITE)) {
		Logger::Log("agency", "[TCP] AGENCY_INVITE denied: user %lld lacks the invite permission\n",
			(long long)user_id_);
		send_agency_message(14258, target_name);  // "Your rank does not allow..."
		return;
	}

	int64_t target_user = 0;
	std::shared_ptr<TcpSession> target_session;
	{
		std::lock_guard<std::mutex> lock(sessions_mutex_);
		for (auto& kv : g_sessions_) {
			auto s = kv.second.lock();
			if (s && s->player_name == target_name && s->user_id_ > 0) {
				target_session = s;
				target_user = s->user_id_;
				break;
			}
		}
	}
	if (!target_session) {
		// Offline players can't be invited (the popup is a live push), and the
		// client's own message for that case is "character was not found".
		Logger::Log("agency", "[TCP] AGENCY_INVITE: '%s' not online\n", target_name.c_str());
		send_agency_message(14259, target_name);
		return;
	}
	if (target_user == user_id_) return;
	const int64_t their_agency = Database::GetAgencyIdForUser(target_user);
	if (their_agency != 0) {
		Logger::Log("agency", "[TCP] AGENCY_INVITE: '%s' already in an agency\n",
			target_name.c_str());
		// 14260 "is already a member." / 14262 "is a member of another agency."
		send_agency_message(their_agency == my_agency ? 14260 : 14262, target_name);
		return;
	}

	{
		std::lock_guard<std::mutex> lock(pending_agency_mutex_);
		if (pending_agency_invites_.count(target_user)) {
			send_agency_message(14267, target_name);  // "has a pending invite."
			return;
		}
		pending_agency_invites_[target_user] = my_agency;
	}
	target_session->send_agency_invitation(agency->name, player_name);
	send_agency_message(14261, target_name);  // "Invite to join agency was sent to..."
}

void TcpSession::handle_agency_accept()
{
	int64_t agency_id = 0;
	{
		std::lock_guard<std::mutex> lock(pending_agency_mutex_);
		auto it = pending_agency_invites_.find(user_id_);
		if (it == pending_agency_invites_.end()) {
			Logger::Log("agency", "[TCP] AGENCY_ACCEPT: no pending invite for user %lld\n",
				(long long)user_id_);
			return;
		}
		agency_id = it->second;
		pending_agency_invites_.erase(it);
	}

	// rank_id 2 = the seeded "Member" rank (see CreateAgency).
	if (!Database::AddAgencyMember(agency_id, user_id_, selected_character_id_,
	                               player_name, 2)) {
		return;
	}
	Logger::Log("agency", "[TCP] AGENCY_ACCEPT: user %lld joined agency %lld\n",
		(long long)user_id_, (long long)agency_id);
	ChatSession::AgencyMessage(agency_id, player_name + " has joined the agency.");
	// Roster + alliance both: the agency I just joined may already be in an
	// alliance, and the Alliance tab won't refresh on its own until opened.
	send_agency_get_roster_response();
	send_alliance_member_list_response();
}

// AGENCY_PROMOTE (0xBB) / AGENCY_DEMOTE (0xBC). Client sends the member's
// PLAYER_ID, which is the character_id we put in the DATA_SET_MEMBERS rows
// (UC: TgAgencyData::Promote/Demote(int nPlayerId)). Ranks are ordered by
// rank_level ASC (0 = Leader), so promote = previous rank in that list.
void TcpSession::handle_agency_rank_change(const PacketView& pkt, bool promote)
{
	const int64_t target_char = (int64_t)pkt.Read4B(GA_T::PLAYER_ID).value_or(0);
	int64_t my_agency = Database::GetAgencyIdForUser(user_id_);
	Logger::Log("agency", "[TCP] AGENCY_%s target_char=%lld user=%lld agency=%lld\n",
		promote ? "PROMOTE" : "DEMOTE", (long long)target_char,
		(long long)user_id_, (long long)my_agency);
	if (target_char == 0 || my_agency == 0) return;

	auto info = Database::GetAgencyInfo(my_agency);
	if (!info) return;

	const Database::AgencyMemberRow* me = nullptr;
	const Database::AgencyMemberRow* target = nullptr;
	for (const auto& m : info->members) {
		if (m.user_id == user_id_)          me = &m;
		if (m.character_id == target_char)  target = &m;
	}
	if (!me || !target) return;

	auto level_of = [&](int rank_id) {
		for (const auto& rk : info->ranks) if (rk.rank_id == rank_id) return rk.rank_level;
		return 9999;
	};
	// info->ranks comes back ordered by rank_level ASC.
	size_t idx = info->ranks.size();
	for (size_t i = 0; i < info->ranks.size(); ++i) {
		if (info->ranks[i].rank_id == target->rank_id) { idx = i; break; }
	}
	if (idx >= info->ranks.size()) return;
	// idx 0 = the rank_level 0 Leader rank — promoting INTO it is TransferLeader
	// (a separate native), so promote stops one below.
	if (promote && idx <= 1) return;
	if (!promote && idx + 1 >= info->ranks.size()) return; // already bottom rank
	const auto& new_rank = info->ranks[promote ? idx - 1 : idx + 1];

	if (!agency_has_perm(*info, user_id_, promote ? Database::AGENCY_PERM_PROMOTE
	                                              : Database::AGENCY_PERM_DEMOTE)) {
		Logger::Log("agency", "[TCP] AGENCY rank change denied: no permission\n");
		return;
	}
	// Only outrank-ers may act, and never onto/above your own rank.
	const int my_level = level_of(me->rank_id);
	if (my_level >= level_of(target->rank_id) || my_level >= new_rank.rank_level) {
		Logger::Log("agency", "[TCP] AGENCY rank change denied: my_level=%d target_level=%d new_level=%d\n",
			my_level, level_of(target->rank_id), new_rank.rank_level);
		return;
	}

	if (!Database::SetAgencyMemberRank(my_agency, target_char, new_rank.rank_id)) return;
	// The affected member (and everyone else) picks this up on the 2s roster poll.
	send_agency_get_roster_response();
}

// AGENCY_UPDATE_RANKS (0xCB) — the Management tab's rank editor Submit. Sends
// DATA_SET_RANKS (0x193) with EVERY rank row: RANK_ID(0x417), NAME(0x370),
// PERMISSION_FLAGS(0x3B0), RANK_LEVEL(0x418) — so add / rename / delete /
// permission edits all arrive as one replacement set. Leader only.
void TcpSession::handle_agency_update_ranks(const PacketView& pkt)
{
	int64_t my_agency = Database::GetAgencyIdForUser(user_id_);
	if (my_agency == 0) return;
	auto info = Database::GetAgencyInfo(my_agency);
	if (!info) return;

	const auto* me = agency_member_by_user(*info, user_id_);
	if (!me || agency_rank_level(*info, me->rank_id) != 0) {
		Logger::Log("agency", "[TCP] AGENCY_UPDATE_RANKS rejected: user %lld is not the leader\n",
			(long long)user_id_);
		return;
	}

	std::vector<Database::AgencyRankRow> ranks;
	for (const auto& row : pkt.GetDataSet(GA_T::DATA_SET_RANKS)) {
		Database::AgencyRankRow rk;
		rk.rank_id     = (int)row.Read4B(GA_T::RANK_ID).value_or(0);
		rk.rank_level  = (int)row.Read4B(GA_T::RANK_LEVEL).value_or(0);
		rk.permissions = (int)row.Read4B(GA_T::PERMISSION_FLAGS).value_or(0);
		rk.rank_name   = row.ReadString(GA_T::NAME).value_or("");
		ranks.push_back(std::move(rk));
	}
	Logger::Log("agency", "[TCP] AGENCY_UPDATE_RANKS user=%lld rows=%d\n",
		(long long)user_id_, (int)ranks.size());
	if (ranks.empty()) return;

	if (!Database::ReplaceAgencyRanks(my_agency, ranks)) return;
	send_agency_get_roster_response();
	for (int64_t uid : Database::GetAgencyMemberUserIds(my_agency)) {
		if (uid != user_id_) DeliverAgencyRefresh(uid);
	}
}

// AGENCY_SET_NOTE (0xC4) — the four text edits share this opcode; which one is
// meant is told by the tag present (UC: TgAgencyData::SetMOTD(string),
// SetDescription(string), SetPublicComment/SetOfficerComment(int nPlayerId,
// string)). A PLAYER_ID alongside the text = a per-member note.
void TcpSession::handle_agency_set_note(const PacketView& pkt)
{
	int64_t my_agency = Database::GetAgencyIdForUser(user_id_);
	if (my_agency == 0) return;
	auto info = Database::GetAgencyInfo(my_agency);
	if (!info) return;

	const auto* me = agency_member_by_user(*info, user_id_);
	if (!me) return;

	auto motd        = pkt.ReadString(GA_T::AGENCY_MOTD);
	auto information = pkt.ReadString(GA_T::AGENCY_INFORMATION);
	auto public_note = pkt.ReadString(GA_T::PUBLIC_COMMENT);
	auto officer_note= pkt.ReadString(GA_T::OFFICER_COMMENT);
	// Fallback to the caller's OWN member row: comments are keyed by the
	// join-time snapshot character_id, not whichever character is being played.
	const int64_t target_char = (int64_t)pkt.Read4B(GA_T::PLAYER_ID)
		.value_or((uint32_t)me->character_id);

	Logger::Log("agency", "[TCP] AGENCY_SET_NOTE user=%lld motd=%d info=%d pub=%d off=%d target=%lld\n",
		(long long)user_id_, (int)motd.has_value(), (int)information.has_value(),
		(int)public_note.has_value(), (int)officer_note.has_value(), (long long)target_char);

	bool changed = false;
	if (motd && agency_has_perm(*info, user_id_, Database::AGENCY_PERM_EDIT_MOTD))
		changed |= Database::SetAgencyText(my_agency, true, *motd);
	if (information && agency_has_perm(*info, user_id_, Database::AGENCY_PERM_EDIT_DESCRIPTION))
		changed |= Database::SetAgencyText(my_agency, false, *information);
	if (public_note && agency_has_perm(*info, user_id_, Database::AGENCY_PERM_EDIT_PUBLIC_MSG))
		changed |= Database::SetAgencyMemberComment(my_agency, target_char, false, *public_note);
	if (officer_note && agency_has_perm(*info, user_id_, Database::AGENCY_PERM_EDIT_OFFICER_MSG))
		changed |= Database::SetAgencyMemberComment(my_agency, target_char, true, *officer_note);
	if (!changed) return;

	send_agency_get_roster_response();
	// MOTD/description are agency-wide — everyone else's panel shows them too.
	for (int64_t uid : Database::GetAgencyMemberUserIds(my_agency)) {
		if (uid != user_id_) DeliverAgencyRefresh(uid);
	}
}

// AGENCY_UPDATE_RECRUITING (0xCA) — the Recruiting tab's Submit. Observed:
// RECRUITING_LISTING_TEXT(0x41F) + RECRUITING_FLAG(0x41E) +
// RECRUITING_SUB_ONLY_FLAG(0x420); both flags are "y"/"n" strings, same as the
// roster response direction.
void TcpSession::handle_agency_update_recruiting(const PacketView& pkt)
{
	int64_t my_agency = Database::GetAgencyIdForUser(user_id_);
	if (my_agency == 0) return;
	auto info = Database::GetAgencyInfo(my_agency);
	if (!info) return;

	auto flag_of = [&](uint16_t tag, bool fallback) {
		auto s = pkt.ReadString(tag);
		if (!s || s->empty()) return fallback;
		const char c = (*s)[0];
		return c == 'y' || c == 'Y' || c == 't' || c == 'T';
	};
	const std::string text = pkt.ReadString(GA_T::RECRUITING_LISTING_TEXT)
		.value_or(info->recruiting_text);
	const bool recruiting = flag_of(GA_T::RECRUITING_FLAG,          info->recruiting);
	const bool sub_only   = flag_of(GA_T::RECRUITING_SUB_ONLY_FLAG, info->sub_only);

	Logger::Log("agency", "[TCP] AGENCY_UPDATE_RECRUITING user=%lld recruiting=%d sub_only=%d text='%s'\n",
		(long long)user_id_, (int)recruiting, (int)sub_only, text.c_str());

	if (!Database::SetAgencyRecruiting(my_agency, text, recruiting, sub_only)) return;
	send_agency_get_roster_response();
	for (int64_t uid : Database::GetAgencyMemberUserIds(my_agency)) {
		if (uid != user_id_) DeliverAgencyRefresh(uid);
	}
}

// AGENCY_SET_OWNER (0xC6) — Management tab's "Transfer Leader". The client
// resolves the typed name itself and sends the target's PLAYER_ID
// (= character_id). Leader takes the target's old rank; target takes rank 0.
void TcpSession::handle_agency_set_owner(const PacketView& pkt)
{
	const int64_t target_char = (int64_t)pkt.Read4B(GA_T::PLAYER_ID).value_or(0);
	int64_t my_agency = Database::GetAgencyIdForUser(user_id_);
	Logger::Log("agency", "[TCP] AGENCY_SET_OWNER target_char=%lld user=%lld agency=%lld\n",
		(long long)target_char, (long long)user_id_, (long long)my_agency);
	if (target_char == 0 || my_agency == 0) return;

	auto info = Database::GetAgencyInfo(my_agency);
	if (!info || info->leader_user_id != user_id_) {
		Logger::Log("agency", "[TCP] AGENCY_SET_OWNER rejected: user %lld is not the leader\n",
			(long long)user_id_);
		return;
	}
	const Database::AgencyMemberRow* target = nullptr;
	for (const auto& m : info->members) if (m.character_id == target_char) target = &m;
	if (!target || target->user_id == user_id_) return;

	// Leader drops to the rank just below rank_level 0 (ranks are level-ASC).
	const int demoted_rank = info->ranks.size() > 1 ? info->ranks[1].rank_id : 0;
	const int64_t new_leader_user = target->user_id;

	Database::SetAgencyMemberRank(my_agency, target_char, 0);
	Database::SetAgencyMemberRank(my_agency, selected_character_id_, demoted_rank);
	Database::SetAgencyLeader(my_agency, new_leader_user);

	send_agency_get_roster_response();
	for (int64_t uid : Database::GetAgencyMemberUserIds(my_agency)) {
		if (uid != user_id_) DeliverAgencyRefresh(uid);
	}
}

// Kick a member: AGENCY_PLAYER_REMOVE (0xBF), or AGENCY_REMOVE (0xBD) carrying
// someone else's PLAYER_ID. Self-targeted / no target = leave-or-disband.
void TcpSession::handle_agency_kick(int64_t target_char)
{
	int64_t my_agency = Database::GetAgencyIdForUser(user_id_);
	Logger::Log("agency", "[TCP] AGENCY kick target_char=%lld user=%lld agency=%lld\n",
		(long long)target_char, (long long)user_id_, (long long)my_agency);
	if (target_char == 0 || my_agency == 0) return;

	auto info = Database::GetAgencyInfo(my_agency);
	if (!info) return;

	const Database::AgencyMemberRow* me = nullptr;
	const Database::AgencyMemberRow* target = nullptr;
	for (const auto& m : info->members) {
		if (m.user_id == user_id_)         me = &m;
		if (m.character_id == target_char) target = &m;
	}
	if (!me || !target) return;

	auto level_of = [&](int rank_id) {
		for (const auto& rk : info->ranks) if (rk.rank_id == rank_id) return rk.rank_level;
		return 9999;
	};
	if (!agency_has_perm(*info, user_id_, Database::AGENCY_PERM_KICK)) {
		Logger::Log("agency", "[TCP] AGENCY kick denied: no permission\n");
		return;
	}
	if (level_of(me->rank_id) >= level_of(target->rank_id)) {
		Logger::Log("agency", "[TCP] AGENCY kick denied: target outranks or equals kicker\n");
		return;
	}

	const int64_t kicked_user = target->user_id;
	const std::string kicked_name = target->player_name;
	if (!Database::RemoveAgencyMember(my_agency, kicked_user)) return;
	ChatSession::AgencyMessage(my_agency, kicked_name + " has left the agency.");
	send_agency_get_roster_response();
	// Push the reset to the kicked player too: their agency panel would clear on
	// its own roster poll, but the Alliance tab only refreshes while that tab is
	// open, so without this it stays stale until relog.
	DeliverAgencyRefresh(kicked_user);
}

// Push the caller's CURRENT agency + alliance state to whichever live session
// owns target_user_id (so it doubles as the "no agency"/"no alliance" reset).
// Needed whenever a player's agency or alliance changes without them asking —
// the roster poll self-heals the AgentInfo panel, but the Alliance tab only
// refreshes while it's open, so it stays stale until relog otherwise.
void TcpSession::DeliverAgencyRefresh(int64_t target_user_id)
{
	if (target_user_id <= 0) return;
	std::shared_ptr<TcpSession> s;
	{
		std::lock_guard<std::mutex> lock(sessions_mutex_);
		for (auto& kv : g_sessions_) {
			auto cand = kv.second.lock();
			if (cand && cand->user_id_ == target_user_id) { s = cand; break; }
		}
	}
	if (!s) return;
	s->send_agency_get_roster_response();
	s->send_alliance_member_list_response();
}

// Agency status/error line (the Invite tab's message label). The full set of
// templates exists in asm_data_set_msg_translations: 14258 no permission, 14259
// character not found, 14260 already a member, 14261 invite sent, 14262 member
// of another agency, 14265 you have no agency, 14267 has a pending invite.
// Carrier: echoed on AGENCY_INVITE (0xB5) — the request opcode — with MSG_ID +
// the @@player_name@@ token. Tested: renders in the Invite tab's label, an OK
// dialog, and the chat log. Do NOT reuse 0xB6, that one raises the HUD dialog.
void TcpSession::send_agency_message(uint32_t msg_id, const std::string& player_name_token)
{
	std::vector<uint8_t> response;
	uint16_t packet_type = GA_U::AGENCY_INVITE;
	uint16_t item_count = 2;
	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);
	Write4B(response,     GA_T::MSG_ID,      msg_id);
	WriteString(response, GA_T::PLAYER_NAME, player_name_token);
	Logger::Log("agency", "[TCP] send agency message msg_id=%u token='%s' to user=%lld\n",
		msg_id, player_name_token.c_str(), (long long)user_id_);
	send_response(response);
}

void TcpSession::send_agency_invitation(const std::string& agency_name,
                                        const std::string& inviter_leader_name)
{
	// MSG_ID 14266 = "@@leader_name@@ has invited you to join agency
	// \"@@agency_name@@\"." — tokens substitute by field name.
	// NOT reversed at the client yet (unlike the roster/alliance receivers): the
	// client shows this as a HUD dialog — TgUIPrimaryHUD_DialogQuery.HUDDialogType
	// DialogInviteToAgency, the same widget the team invite (0x4B) drives — so the
	// shape mirrors send_team_invitation_popup (MSG_ID + LEADER_NAME), plus
	// AGENCY_NAME for the second token. Confirm on first test.
	std::vector<uint8_t> response;
	uint16_t packet_type = GA_U::AGENCY_INVITATION;
	uint16_t item_count = 3;
	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);
	Write4B(response,     GA_T::MSG_ID,      14266);
	WriteString(response, GA_T::LEADER_NAME, inviter_leader_name);
	WriteString(response, GA_T::AGENCY_NAME, agency_name);
	Logger::Log("agency", "[TCP] send AGENCY_INVITATION agency='%s' from '%s' to user=%lld\n",
		agency_name.c_str(), inviter_leader_name.c_str(), (long long)user_id_);
	send_response(response);
}

// Alliance member-list payload, matching the client TgAllianceData receiver
// (reversed at client FUN_113ce850). Gate is ROSTER_FLAGS bit0 (clears
// m_bNoAlliance). Alliance name = NAME(0x370); owner agency name = AGENCY_NAME.
// Returns top-level field count (0 if the caller's agency has no alliance).
int TcpSession::append_alliance_payload(std::vector<uint8_t>& response)
{
	int64_t agency_id = Database::GetAgencyIdForUser(user_id_);
	if (agency_id == 0) return 0;
	int64_t alliance_id = Database::GetAllianceIdForAgency(agency_id);
	if (alliance_id == 0) return 0;

	auto info = Database::GetAllianceInfo(alliance_id);
	if (!info) return 0;

	// bit0 = core present (clears m_bNoAlliance); bit2 = member-agency data set
	// present (the receiver gates DATA_SET_AGENCIES on it). Client requests flags=5.
	Write4B(response,     GA_T::ROSTER_FLAGS,     0x5);
	WriteString(response, GA_T::NAME,             info->name);              // 0x370
	WriteString(response, GA_T::AGENCY_NAME,      info->owner_agency_name); // 0x24
	Write4B(response,     GA_T::ALLIANCE_ID,      (uint32_t)info->id);
	Write4B(response,     GA_T::OWNER_AGENCY_ID,  (uint32_t)info->owner_agency_id);
	Write4B(response,     GA_T::COUNT,            (uint32_t)info->members.size());
	// "Formed <date>" line. The client's DATETIME formatter (FUN_10955ab0) reads
	// this double as DAYS SINCE 1900-01-01 (input 0 -> 01/01/1900). Convert from
	// unix seconds: days = (unix + 2208988800) / 86400  (offset = 1900->1970 secs).
	const double kSecs1900to1970 = 2208988800.0;
	double days_since_1900 = ((double)info->created_at + kSecs1900to1970) / 86400.0;
	WriteDouble(response, GA_T::CREATED_DATETIME, days_since_1900);

	// DATA_SET_AGENCIES — rows: AGENCY_NAME, AGENCY_ID, PLAYER_COUNT, TERRITORY_COUNT.
	append(response, GA_T::DATA_SET_AGENCIES & 0xFF, GA_T::DATA_SET_AGENCIES >> 8);
	append(response, info->members.size() & 0xFF, (info->members.size() >> 8) & 0xFF);
	for (const auto& m : info->members) {
		append(response, 0x04, 0x00);  // 4 fields
		WriteString(response, GA_T::AGENCY_NAME,     m.agency_name);
		Write4B(response,     GA_T::AGENCY_ID,       (uint32_t)m.agency_id);
		Write4B(response,     GA_T::PLAYER_COUNT,    (uint32_t)m.member_count);
		Write4B(response,     GA_T::TERRITORY_COUNT, (uint32_t)m.territory_count);
	}

	// ROSTER_FLAGS, NAME, AGENCY_NAME, ALLIANCE_ID, OWNER_AGENCY_ID, COUNT,
	// CREATED_DATETIME, DATA_SET_AGENCIES.
	return 8;
}

// The client's alliance receiver needs a DEFINITIVE answer to show the Alliance
// tab: either the alliance data, or the explicit "no alliance" signal
// MSG_ID==0x624F (which sets m_bNoAlliance + runs ClearData, unlocking the
// in-tab Create panel). An empty response is ignored and leaves the tab blank.
void TcpSession::send_alliance_member_list_response()
{
	std::vector<uint8_t> payload;
	int fields = append_alliance_payload(payload);

	std::vector<uint8_t> response;
	uint16_t packet_type = GA_U::ALLIANCE_GET_MEMBER_LIST;

	if (fields == 0) {
		// "You are not in an alliance."
		uint16_t item_count = 1;
		append(response, packet_type & 0xFF, packet_type >> 8);
		append(response, item_count & 0xFF, item_count >> 8);
		Write4B(response, GA_T::MSG_ID, 0x624F);
		send_response(response);
		return;
	}

	uint16_t item_count = (uint16_t)fields;
	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);
	WriteNBytesRaw(response, payload);

	send_response(response);
}

void TcpSession::handle_alliance_create(const PacketView& pkt)
{
	// Observed tag is NAME (0x370); the other two are harmless fallbacks.
	std::string name = pkt.ReadString(GA_T::ALLIANCE_NAME)
		.value_or(pkt.ReadString(GA_T::NAME)
		.value_or(pkt.ReadString(GA_T::AGENCY_NAME).value_or("")));

	Logger::Log("agency", "[TCP] ALLIANCE_CREATE name='%s' user=%lld\n",
		name.c_str(), (long long)user_id_);

	if (name.empty() || user_id_ <= 0) return;

	// Must be in an agency AND be its leader to found an alliance.
	int64_t agency_id = Database::GetAgencyIdForUser(user_id_);
	if (agency_id == 0) {
		Logger::Log("agency", "[TCP] ALLIANCE_CREATE rejected: user %lld not in an agency\n",
			(long long)user_id_);
		return;
	}
	auto agency = Database::GetAgencyInfo(agency_id);
	if (!agency || agency->leader_user_id != user_id_) {
		Logger::Log("agency", "[TCP] ALLIANCE_CREATE rejected: user %lld not agency leader\n",
			(long long)user_id_);
		return;
	}

	int64_t alliance_id = Database::CreateAlliance(name, agency_id);
	if (alliance_id == 0) {
		Logger::Log("agency", "[TCP] ALLIANCE_CREATE rejected (dup name or agency already allied)\n");
		return;
	}

	// Push the member list so the client's TgAllianceData clears m_bNoAlliance.
	send_alliance_member_list_response();
	// My agency-mates just gained an alliance too.
	for (int64_t uid : Database::GetAgencyMemberUserIds(agency_id)) {
		if (uid != user_id_) DeliverAgencyRefresh(uid);
	}
}


void TcpSession::handle_alliance_disband()
{
	int64_t agency_id = Database::GetAgencyIdForUser(user_id_);
	int64_t alliance_id = agency_id ? Database::GetAllianceIdForAgency(agency_id) : 0;
	if (alliance_id == 0) { send_alliance_member_list_response(); return; }

	auto info = Database::GetAllianceInfo(alliance_id);
	if (!info || info->owner_agency_id != agency_id) {
		Logger::Log("agency", "[TCP] ALLIANCE_DISBAND rejected: agency %lld does not own alliance %lld\n",
			(long long)agency_id, (long long)alliance_id);
		return;  // only the owning agency can disband
	}

	// Collect everyone in the alliance BEFORE the delete — after it, the
	// membership rows are gone and there's no way to find them.
	auto affected = Database::GetAllianceMemberUserIds(alliance_id);
	Database::DisbandAlliance(alliance_id);
	send_alliance_member_list_response();
	// Push the reset to every other member agency's players: their Alliance tab
	// (and the AgentInfo line) would otherwise stay stale until relog.
	for (int64_t uid : affected) {
		if (uid != user_id_) DeliverAgencyRefresh(uid);
	}
}

// ALLIANCE_REMOVE (0xD3) handles both "owner kicks a member agency" and "member
// agency leaves" — both send AGENCY_ID of the agency to drop.
void TcpSession::handle_alliance_remove(const PacketView& pkt)
{
	uint32_t target_agency = pkt.Read4B(GA_T::AGENCY_ID).value_or(0);
	int64_t my_agency = Database::GetAgencyIdForUser(user_id_);
	int64_t alliance_id = my_agency ? Database::GetAllianceIdForAgency(my_agency) : 0;
	Logger::Log("agency", "[TCP] ALLIANCE_REMOVE target_agency=%u my_agency=%lld alliance=%lld\n",
		target_agency, (long long)my_agency, (long long)alliance_id);
	if (target_agency == 0 || alliance_id == 0) return;

	auto info = Database::GetAllianceInfo(alliance_id);
	if (!info) return;

	const bool leaving = ((int64_t)target_agency == my_agency);
	const bool is_owner = (info->owner_agency_id == my_agency);
	if (!leaving && !is_owner) {
		Logger::Log("agency", "[TCP] ALLIANCE_REMOVE rejected: not owner and not self-leave\n");
		return;
	}
	if ((int64_t)target_agency == info->owner_agency_id) {
		// The owner agency can't be removed from its own alliance — that's a disband.
		Logger::Log("agency", "[TCP] ALLIANCE_REMOVE: target is owner agency; use disband\n");
		return;
	}
	// Target must actually be in THIS alliance.
	if (Database::GetAllianceIdForAgency((int64_t)target_agency) != alliance_id) {
		Logger::Log("agency", "[TCP] ALLIANCE_REMOVE: agency %u not in alliance %lld\n",
			target_agency, (long long)alliance_id);
		return;
	}

	// Both sides change: the dropped agency loses the alliance, the remaining
	// ones lose a row. Collect before the delete so the dropped agency's players
	// are still reachable through the alliance join.
	auto affected = Database::GetAllianceMemberUserIds(alliance_id);
	Database::RemoveAgencyFromAlliance((int64_t)target_agency);
	send_alliance_member_list_response();
	for (int64_t uid : affected) {
		if (uid != user_id_) DeliverAgencyRefresh(uid);
	}
}

void TcpSession::handle_alliance_invite(const PacketView& pkt)
{
	std::string leader_name = pkt.ReadString(GA_T::PLAYER_NAME).value_or("");
	Logger::Log("agency", "[TCP] ALLIANCE_INVITE target-leader='%s' user=%lld\n",
		leader_name.c_str(), (long long)user_id_);
	if (leader_name.empty() || user_id_ <= 0) return;

	// I must own an alliance.
	int64_t my_agency = Database::GetAgencyIdForUser(user_id_);
	int64_t alliance_id = my_agency ? Database::GetAllianceIdForAgency(my_agency) : 0;
	if (alliance_id == 0) return;
	auto alliance = Database::GetAllianceInfo(alliance_id);
	if (!alliance || alliance->owner_agency_id != my_agency) {
		Logger::Log("agency", "[TCP] ALLIANCE_INVITE rejected: user %lld not alliance owner\n",
			(long long)user_id_);
		return;
	}

	// Resolve the target agency by its leader's player name.
	int64_t target_agency = Database::GetAgencyIdByLeaderName(leader_name);
	if (target_agency == 0 || target_agency == my_agency) {
		Logger::Log("agency", "[TCP] ALLIANCE_INVITE: no other agency led by '%s'\n",
			leader_name.c_str());
		return;
	}
	if (Database::GetAllianceIdForAgency(target_agency) != 0) {
		Logger::Log("agency", "[TCP] ALLIANCE_INVITE: target agency %lld already in an alliance\n",
			(long long)target_agency);
		return;
	}

	{
		std::lock_guard<std::mutex> lock(pending_alliance_mutex_);
		pending_alliance_invites_[target_agency] = alliance_id;
	}
	auto target = Database::GetAgencyInfo(target_agency);
	int64_t target_user = target ? target->leader_user_id : 0;
	// @@leader_name@@ in the popup = the inviting leader (me).
	DeliverAllianceInvitation(target_user, alliance->name, player_name, alliance_id);
}

void TcpSession::handle_alliance_accept()
{
	int64_t my_agency = Database::GetAgencyIdForUser(user_id_);
	if (my_agency == 0) return;

	int64_t alliance_id = 0;
	{
		std::lock_guard<std::mutex> lock(pending_alliance_mutex_);
		auto it = pending_alliance_invites_.find(my_agency);
		if (it == pending_alliance_invites_.end()) {
			Logger::Log("agency", "[TCP] ALLIANCE_ACCEPT: no pending invite for agency %lld\n",
				(long long)my_agency);
			return;
		}
		alliance_id = it->second;
		pending_alliance_invites_.erase(it);
	}

	if (!Database::AddAgencyToAlliance(alliance_id, my_agency)) {
		Logger::Log("agency", "[TCP] ALLIANCE_ACCEPT: AddAgencyToAlliance(%lld,%lld) failed\n",
			(long long)alliance_id, (long long)my_agency);
		return;
	}
	Logger::Log("agency", "[TCP] ALLIANCE_ACCEPT: agency %lld joined alliance %lld\n",
		(long long)my_agency, (long long)alliance_id);
	send_alliance_member_list_response();
	// Everyone already in the alliance gains a member row — push it to them too.
	for (int64_t uid : Database::GetAllianceMemberUserIds(alliance_id)) {
		if (uid != user_id_) DeliverAgencyRefresh(uid);
	}
}

bool TcpSession::DeliverAllianceInvitation(int64_t target_user_id,
                                           const std::string& alliance_name,
                                           const std::string& inviter_leader_name,
                                           int64_t alliance_id)
{
	if (target_user_id <= 0) return false;
	std::lock_guard<std::mutex> lock(sessions_mutex_);
	for (auto& kv : g_sessions_) {
		auto s = kv.second.lock();
		if (s && s->user_id_ == target_user_id) {
			s->send_alliance_invitation(alliance_name, inviter_leader_name, alliance_id);
			return true;
		}
	}
	Logger::Log("agency", "[TCP] DeliverAllianceInvitation: target user %lld not online\n",
		(long long)target_user_id);
	return false;
}

void TcpSession::send_alliance_invitation(const std::string& alliance_name,
                                          const std::string& inviter_leader_name,
                                          int64_t alliance_id)
{
	// The popup is a MSG_ID template + @@token@@ substitution (like team invites).
	// MSG_ID 25111 = "Invitation from @@leader_name@@ to join alliance
	// @@alliance_name@@" (asm_data_set_msg_translations). Tokens map by name:
	// @@leader_name@@ -> LEADER_NAME, @@alliance_name@@ -> ALLIANCE_NAME.
	std::vector<uint8_t> response;
	uint16_t packet_type = GA_U::ALLIANCE_INVITATION;
	uint16_t item_count = 4;
	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);
	Write4B(response,     GA_T::MSG_ID,        25111);
	WriteString(response, GA_T::LEADER_NAME,   inviter_leader_name);
	WriteString(response, GA_T::ALLIANCE_NAME, alliance_name);
	Write4B(response,     GA_T::ALLIANCE_ID,   (uint32_t)alliance_id);
	Logger::Log("agency", "[TCP] send ALLIANCE_INVITATION alliance='%s' from '%s' to user=%lld\n",
		alliance_name.c_str(), inviter_leader_name.c_str(), (long long)user_id_);
	send_response(response);
}

void TcpSession::send_query_players_response(const PacketView& pkt)
{
	// CALLER_ID is the GObjObjects index of the client's TgDataSet; without
	// it MarshalReceived2 can't route the response (see player-search-tcp-protocol.md).
	const uint32_t caller_id = pkt.Read4B(GA_T::CALLER_ID).value_or(0);
	if (caller_id == 0) {
		Logger::Log("tcp", "[TCP] QUERY_PLAYERS without CALLER_ID, dropping\n");
		return;
	}

	// Filters — absent field = no constraint.
	auto name_filter     = pkt.ReadString(GA_T::PLAYER_NAME);
	auto agency_filter   = pkt.ReadString(GA_T::AGENCY_NAME);
	auto alliance_filter = pkt.ReadString(GA_T::ALLIANCE_NAME);
	auto level_min       = pkt.Read4B(GA_T::LEVEL_MIN);
	auto level_max       = pkt.Read4B(GA_T::LEVEL_MAX);
	auto profile_filter  = pkt.Read4B(GA_T::PROFILE_ID);
	auto team_filter     = pkt.Read1B(GA_T::TEAM_FLAG);
	auto mission_filter  = pkt.ReadString(GA_T::MISSION_FLAG);  // string flag "T"/"F"
	// SYS_AVA_TEAMS_OK (the Team menu's AvA checkbox) isn't tracked yet — ignored.

	auto to_lower = [](std::string s) {
		for (auto& c : s) c = (char)std::tolower((unsigned char)c);
		return s;
	};
	auto contains_ci = [&](const std::string& haystack, const std::string& needle) {
		return to_lower(haystack).find(to_lower(needle)) != std::string::npos;
	};

	constexpr uint32_t kLevel   = 0x32;  // levels aren't tracked; 50 everywhere (matches GSC_CHARACTER_LIST)
	// send_response chunks big payloads, so this is a UI sanity bound: the
	// Team menu list scrolls, the standalone search menu shows 16 (paging
	// natives are no-op stubs in this client build).
	constexpr size_t   kMaxRows = 50;

	const auto players = InstanceRegistry::GetActiveSearchablePlayers();
	const auto affiliations = Database::GetAffiliationsByCharacter();

	std::vector<uint8_t> rows;
	size_t row_count = 0;
	for (const auto& p : players) {
		if (row_count >= kMaxRows) break;
		const bool teamed = TeamService::IsTeamed(p.session_guid);
		Database::AffiliationRow aff;
		if (auto a = affiliations.find(p.character_id); a != affiliations.end())
			aff = a->second;
		if (name_filter && !contains_ci(p.player_name, *name_filter)) continue;
		if (agency_filter && !agency_filter->empty() &&
			!contains_ci(aff.agency_name, *agency_filter)) continue;
		if (alliance_filter && !alliance_filter->empty() &&
			!contains_ci(aff.alliance_name, *alliance_filter)) continue;
		if (level_min && kLevel < *level_min) continue;
		if (level_max && kLevel > *level_max) continue;
		if (profile_filter && p.profile_id != *profile_filter) continue;
		if (team_filter && teamed != (*team_filter != 0)) continue;
		if (mission_filter && p.in_mission != (*mission_filter == "T")) continue;

		uint32_t map_msg_id = 0;
		if (auto rec = MapGameInfo::LookupByName(p.map_name))
			map_msg_id = rec->friendly_name_msg_id;

		append(rows, 0x0A, 0x00);  // 10 fields per row
		Write4B(rows, GA_T::PLAYER_ID, (uint32_t)p.character_id);
		WriteString(rows, GA_T::PLAYER_NAME, p.player_name);
		WriteString(rows, GA_T::AGENCY_NAME, aff.agency_name);
		WriteString(rows, GA_T::ALLIANCE_NAME, aff.alliance_name);
		Write4B(rows, GA_T::LEVEL, kLevel);
		Write4B(rows, GA_T::PROFILE_ID, p.profile_id);
		Write4B(rows, GA_T::MAP_NAME_MSG_ID, map_msg_id);
		// Always ship SKILL_RATING — the Team menu reads it into an
		// uninitialized stack float when absent.
		WriteFloat(rows, GA_T::SKILL_RATING, 5.0f);
		Write1B(rows, GA_T::TEAM_FLAG, teamed ? 1 : 0);
		WriteString(rows, GA_T::MISSION_FLAG, p.in_mission ? "T" : "F");
		++row_count;
	}

	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::QUERY_PLAYERS;
	uint16_t item_count = 2;  // CALLER_ID + DATA_SET

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	Write4B(response, GA_T::CALLER_ID, caller_id);
	append(response, GA_T::DATA_SET & 0xFF, GA_T::DATA_SET >> 8);
	append(response, row_count & 0xFF, (row_count >> 8) & 0xFF);
	WriteNBytesRaw(response, rows);

	Logger::Log("tcp", "[TCP] QUERY_PLAYERS: caller_id=%u online=%d matched=%d\n",
		caller_id, (int)players.size(), (int)row_count);

	send_response(response);
}

void TcpSession::handle_player_command(const PacketView& pkt)
{
	if (session_guid_.empty()) return;

	// TEXT_VALUE is flagged TYPE_TCP_WCHAR_STR, but the chat path proves this
	// client ships narrow strings on the wire. Read narrow, fall back to wide.
	std::string raw = pkt.ReadString(GA_T::TEXT_VALUE).value_or("");
	if (raw.empty()) {
		if (auto wide = pkt.ReadWideString(GA_T::TEXT_VALUE)) {
			raw.assign(wide->begin(), wide->end());  // ASCII-only narrowing
		}
	}

	// The client forwards the command with its leading '/' intact on some
	// paths and stripped on others — tolerate both.
	size_t start = raw.find_first_not_of(" \t\r\n");
	if (start == std::string::npos) return;
	if (raw[start] == '/') start++;

	size_t sep = raw.find_first_of(" \t", start);
	const std::string token = raw.substr(start, sep == std::string::npos
		? std::string::npos : sep - start);
	std::string rest;
	if (sep != std::string::npos) {
		size_t body = raw.find_first_not_of(" \t", sep);
		if (body != std::string::npos) rest = raw.substr(body);
		while (!rest.empty() && (rest.back() == ' ' || rest.back() == '\t' ||
		                         rest.back() == '\r' || rest.back() == '\n')) {
			rest.pop_back();
		}
	}
	if (token.empty()) return;

	const auto channel = ChatCommand::ChannelForCommandToken(token);
	if (!channel) {
		Logger::Log("chat-command",
			"[ChatCmd] PLAYER_COMMAND guid=%s token='%s' outcome=unknown\n",
			session_guid_.c_str(), token.c_str());
		ChatSession::SystemMessageToGuid(session_guid_,
			"*** Unknown command: /" + token + " ***");
		return;
	}
	if (rest.empty()) {
		ChatSession::SystemMessageToGuid(session_guid_,
			"*** Usage: /" + token + " <message> ***");
		return;
	}

	const bool sent = ChatSession::SendChannelMessageFrom(session_guid_, *channel, rest);
	Logger::Log("chat-command",
		"[ChatCmd] PLAYER_COMMAND guid=%s token='%s' channel=%u outcome=%s\n",
		session_guid_.c_str(), token.c_str(), *channel, sent ? "sent" : "no_chat_session");
	if (!sent) {
		ChatSession::SystemMessageToGuid(session_guid_,
			"*** Chat is not connected ***");
	}
}

void TcpSession::handle_friend_update(const PacketView& pkt)
{
	if (user_id_ == 0) return;
	const auto friend_id = pkt.Read4B(GA_T::FRIEND_PLAYER_ID);

	// Remove: PLAYER_NAME + IGNORE_FLAG + FRIEND_PLAYER_ID + DELETE_FLAG=1.
	if (pkt.Exists(GA_T::DELETE_FLAG)) {
		if (friend_id) {
			Database::RemoveFriend(user_id_, static_cast<int64_t>(*friend_id));
			Logger::Log("friends", "[Friends] user=%lld removed friend_id=%u\n",
				(long long)user_id_, *friend_id);
		}
		return;
	}

	// Note edit: NOTES + FRIEND_PLAYER_ID (no PLAYER_NAME).
	if (auto notes = pkt.ReadString(GA_T::NOTES)) {
		if (friend_id) {
			Database::SetFriendNotes(user_id_, static_cast<int64_t>(*friend_id), *notes);
			Logger::Log("friends", "[Friends] user=%lld set notes for friend_id=%u\n",
				(long long)user_id_, *friend_id);
		}
		return;
	}

	// Add: PLAYER_NAME + IGNORE_FLAG ("y" = ignore list, "n" = friend —
	// bools ride the wire as 1-char strings; client accepts Y/y/T/t as true).
	auto name = pkt.ReadString(GA_T::PLAYER_NAME);
	if (!name || name->empty()) return;
	const std::string flag = pkt.ReadString(GA_T::IGNORE_FLAG).value_or("n");
	const bool ignore = !flag.empty() &&
		(flag[0] == 'y' || flag[0] == 'Y' || flag[0] == 't' || flag[0] == 'T');
	if (Database::AddFriend(user_id_, *name, ignore)) {
		Logger::Log("friends", "[Friends] user=%lld added '%s' ignore=%d\n",
			(long long)user_id_, name->c_str(), ignore ? 1 : 0);
	} else {
		Logger::Log("friends", "[Friends] user=%lld add failed, no such player '%s'\n",
			(long long)user_id_, name->c_str());
		ChatSession::SystemMessageTo(player_name, "Player '" + *name + "' not found.");
	}
}

void TcpSession::send_friends_list()
{
	if (user_id_ == 0) return;
	const auto rows = Database::GetFriendsForUser(user_id_);

	// Online decoration (map / class / profile) from the same snapshot
	// QUERY_PLAYERS uses. A friend absent from it is shown offline.
	const auto online_players = InstanceRegistry::GetActiveSearchablePlayers();

	std::vector<uint8_t> data_rows;
	uint16_t row_count = 0;
	for (const auto& r : rows) {
		if (r.ignore_flag) {
			append(data_rows, 0x04, 0x00);  // 4 fields
			WriteString(data_rows, GA_T::IGNORE_FLAG, "y");
			WriteString(data_rows, GA_T::PLAYER_NAME, r.friend_name);
			WriteString(data_rows, GA_T::NOTES, r.notes);
			Write4B(data_rows, GA_T::FRIEND_PLAYER_ID, static_cast<uint32_t>(r.friend_user_id));
			++row_count;
			continue;
		}

		const InstanceRegistry::SearchablePlayerRow* online = nullptr;
		for (const auto& p : online_players) {
			if (p.player_name == r.friend_name) { online = &p; break; }
		}

		if (online) {
			uint32_t map_msg_id = 0;
			if (auto rec = MapGameInfo::LookupByName(online->map_name))
				map_msg_id = rec->friendly_name_msg_id;
			append(data_rows, 0x09, 0x00);  // 9 fields
			WriteString(data_rows, GA_T::IGNORE_FLAG, "n");
			WriteString(data_rows, GA_T::PLAYER_NAME, r.friend_name);
			WriteString(data_rows, GA_T::NOTES, r.notes);
			Write4B(data_rows, GA_T::FRIEND_PLAYER_ID, static_cast<uint32_t>(r.friend_user_id));
			Write1B(data_rows, GA_T::OFFLINE_FLAG, 0);
			Write4B(data_rows, GA_T::MAP_NAME_MSG_ID, map_msg_id);
			// CLASS_MSG_ID is a WCHAR_STR on the wire; the client converts.
			WriteString(data_rows, GA_T::CLASS_MSG_ID,
				std::to_string(ResolveClassMsgId(online->profile_id, 22976, "FRIENDS_LIST")));
			Write4B(data_rows, GA_T::PROFILE_ID, online->profile_id);
			// LEVEL presence is what routes the row into the client's online
			// list (levels aren't tracked; 50 everywhere, like QUERY_PLAYERS).
			Write4B(data_rows, GA_T::LEVEL, 50);
		} else {
			append(data_rows, 0x05, 0x00);  // 5 fields, no LEVEL → offline list
			WriteString(data_rows, GA_T::IGNORE_FLAG, "n");
			WriteString(data_rows, GA_T::PLAYER_NAME, r.friend_name);
			WriteString(data_rows, GA_T::NOTES, r.notes);
			Write4B(data_rows, GA_T::FRIEND_PLAYER_ID, static_cast<uint32_t>(r.friend_user_id));
			Write1B(data_rows, GA_T::OFFLINE_FLAG, 1);
		}
		++row_count;
	}

	// Reply is packet type FRIEND_GET_LIST carrying DATA_SET_FRIENDS — the
	// client dispatches 0x1AE to its friends-store populate handler, fires
	// the F3 UI refresh event, then feeds the same packet to the chat-side
	// friend/ignore name map.
	std::vector<uint8_t> response;
	uint16_t packet_type = GA_U::FRIEND_GET_LIST;
	uint16_t item_count = 1;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	append(response, GA_T::DATA_SET_FRIENDS & 0xFF, GA_T::DATA_SET_FRIENDS >> 8);
	append(response, row_count & 0xFF, (row_count >> 8) & 0xFF);
	WriteNBytesRaw(response, data_rows);

	send_response(response);
}

void TcpSession::send_start_listen_response()
{
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::GSC_START_LISTEN;
	uint16_t item_count = 15;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	WriteString(response, GA_T::PLAYER_NAME, player_name);
	Write4B(response, GA_T::CHARACTER_ID, 0x2AC950);
	Write4B(response, GA_T::PROFILE_ID, GA_G::PROFILE_ID_ASSAULT);

	Write4B(response, GA_T::CLASS_MSG_ID, 0x022976);
	Write4B(response, GA_T::HOME_MAP_GAME_ID, 0x050B);
	WriteIP(response, GA_T::CHAT_NET_ADDR, host_, s_chat_port_);	// skal - NAT support: per-connection srv address instead of global
	WriteNBytes(response, GA_T::SESSION_GUID, std::vector<uint8_t>(16));

	WriteIP(response, GA_T::HOST_NET_ADDR, "127.0.0.1", 9002);
	WriteString(response, GA_T::MAP_FILENAME, "Rot_Redistribution05");
	Write2B(response, GA_T::PARAMETERS, 0x0);
	Write4B(response, GA_T::MAP_GAME_ID, 0x050B);
	Write4B(response, GA_T::MAP_INSTANCE_ID, 0x1);
	Write1B(response, GA_T::NON_COMBAT, 0x0);
	Write1B(response, GA_T::BRIEFING_MOVIES_ONLY_FLAG, 0x0);
	Write4B(response, GA_T::FRIENDLY_NAME_MSG_ID, 0x0000AB95);

	send_response(response);
}

void TcpSession::send_player_update_client_response()
{
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::PLAYER_UPDATE_CLIENT;
	uint16_t item_count = 2;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	// The site this session was placed on, not a constant: the client uses it to
	// pick which hub/region labels it shows. Falls back to the first enabled site
	// so an unresolved session can never send 0.
	const int reply_site = site_id_ > 0 ? site_id_ : g_site_config.ResolveSite(0, nullptr);
	Write4B(response, GA_T::SYS_SITE_ID, static_cast<uint32_t>(reply_site));
	Write4B(response, GA_T::SYS_AVA_TEAMS_OK, 0x1);

	send_response(response);
}

void TcpSession::send_update_new_mail_count_response()
{
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::UPDATE_NEW_MAIL_COUNT;
	uint16_t item_count = 1;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	Write4B(response, GA_T::NEW_MAIL_COUNT, 0x0);

	send_response(response);
}

void TcpSession::send_add_player_character_response()
{
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::ADD_PLAYER_CHARACTER;
	uint16_t item_count = 6;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	WriteString(response, GA_T::PLAYER_NAME, player_name);
	Write4B(response, GA_T::CHARACTER_ID, static_cast<uint32_t>(selected_character_id_));
	Write4B(response, GA_T::PROFILE_ID, selected_profile_id_);
	Write4B(response, GA_T::CLASS_TYPE_VALUE_ID, GetClassConfig(selected_profile_id_).classTypeValueId);

	Write4B(response, GA_T::CLASS_MSG_ID,
		ResolveClassMsgId(selected_profile_id_, 22976, "ADD_PLAYER_CHARACTER"));
	Write4B(response, GA_T::HOME_MAP_GAME_ID, ResolveHomeMapGameId());

	send_response(response);
}

void TcpSession::send_select_character_response()
{
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::GSC_SELECT_CHARACTER;
	uint16_t item_count = 10;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	// Write4B(response, GA_T::CALLER_ID, 0x0);
	Write4B(response, GA_T::ERROR_CODE, 0x0);
	Write4B(response, GA_T::HOME_MAP_GAME_ID, ResolveHomeMapGameId());
	Write4B(response, GA_T::TASK_FORCE, 0x1);
	Write4B(response, GA_T::CHARACTER_ID, static_cast<uint32_t>(selected_character_id_));
	const uint32_t profile_id = selected_profile_id_ != 0 ? selected_profile_id_ : GA_G::PROFILE_ID_ASSAULT;
	Write4B(response, GA_T::PROFILE_ID, profile_id);
	Write4B(response, GA_T::CLASS_TYPE_VALUE_ID, GetClassConfig(profile_id).classTypeValueId);
	WriteString(response, GA_T::CLASS_MSG_ID,
		std::to_string(ResolveClassMsgId(profile_id, 22976, "GSC_SELECT_CHARACTER")));

	WriteString(response, GA_T::PLAYER_NAME, player_name);
	WriteNBytes(response, GA_T::SESSION_GUID, GuidHexToBytes(session_guid_));
	Logger::Log("tcp", "[%s] send_select_character_response: charId=%lld profile=%u session_guid=%s\n",
		Logger::GetTime(), selected_character_id_, selected_profile_id_, session_guid_.c_str());

	// TODO Phase 8: get instance address from instance registry
	WriteIP(response, GA_T::CHAT_NET_ADDR, host_, s_chat_port_);	// skal - NAT support: per-connection srv address instead of global

	send_response(response);
}

void TcpSession::send_change_map_prep_response()
{
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::CHANGE_MAP_PREP;
	uint16_t item_count = 15;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	WriteString(response, GA_T::PLAYER_NAME, player_name);
	Write4B(response, GA_T::CHARACTER_ID, 0x2AC950);
	Write4B(response, GA_T::PROFILE_ID, GA_G::PROFILE_ID_ASSAULT);

	Write4B(response, GA_T::CLASS_MSG_ID, 0x022976);
	Write4B(response, GA_T::HOME_MAP_GAME_ID, 0x050B);
	WriteIP(response, GA_T::CHAT_NET_ADDR, host_, s_chat_port_);	// skal - NAT support: per-connection srv address instead of global
	WriteNBytes(response, GA_T::SESSION_GUID, std::vector<uint8_t>(16));

	WriteIP(response, GA_T::HOST_NET_ADDR, "127.0.0.1", 9002); // skal - is this bogus !?
	WriteString(response, GA_T::MAP_FILENAME, "Rot_Redistribution05");
	Write2B(response, GA_T::PARAMETERS, 0x0);
	Write4B(response, GA_T::MAP_GAME_ID, 0x050B);
	Write4B(response, GA_T::MAP_INSTANCE_ID, 0x1);
	Write1B(response, GA_T::NON_COMBAT, 0x0);
	Write1B(response, GA_T::BRIEFING_MOVIES_ONLY_FLAG, 0x0);
	Write4B(response, GA_T::FRIENDLY_NAME_MSG_ID, 0x0000AB95);

	send_response(response);
}

void TcpSession::send_change_map_response()
{
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::GSC_CHANGE_MAP;
	uint16_t item_count = 15;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	WriteString(response, GA_T::PLAYER_NAME, player_name);
	Write4B(response, GA_T::CHARACTER_ID, 0x2AC950);
	Write4B(response, GA_T::PROFILE_ID, GA_G::PROFILE_ID_ASSAULT);

	Write4B(response, GA_T::CLASS_MSG_ID, 0x022976);
	Write4B(response, GA_T::HOME_MAP_GAME_ID, 0x050B);
	WriteIP(response, GA_T::CHAT_NET_ADDR, host_, s_chat_port_);	// skal - NAT support: per-connection srv address instead of global
	WriteNBytes(response, GA_T::SESSION_GUID, std::vector<uint8_t>(16));

	WriteIP(response, GA_T::HOST_NET_ADDR, "127.0.0.1", 9002);	// skal - is this bogus !?
	WriteString(response, GA_T::MAP_FILENAME, "Rot_Redistribution05");
	Write2B(response, GA_T::PARAMETERS, 0x0);
	Write4B(response, GA_T::MAP_GAME_ID, 0x050B);
	Write4B(response, GA_T::MAP_INSTANCE_ID, 0x1);
	Write1B(response, GA_T::NON_COMBAT, 0x0);
	Write1B(response, GA_T::BRIEFING_MOVIES_ONLY_FLAG, 0x0);
	Write4B(response, GA_T::FRIENDLY_NAME_MSG_ID, 0x0000AB95);

	send_response(response);
}

void TcpSession::send_match_launch_response()
{
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::GSC_LAUNCH_MAP_INSTANCE;
	uint16_t item_count = 15;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	WriteString(response, GA_T::PLAYER_NAME, player_name);
	Write4B(response, GA_T::CHARACTER_ID, 0x2AC950);
	Write4B(response, GA_T::PROFILE_ID, GA_G::PROFILE_ID_ASSAULT);

	Write4B(response, GA_T::CLASS_MSG_ID, 0x022976);
	Write4B(response, GA_T::HOME_MAP_GAME_ID, 0x050B);
	WriteIP(response, GA_T::CHAT_NET_ADDR, host_, s_chat_port_);	// skal - NAT support: per-connection srv address instead of global
	WriteNBytes(response, GA_T::SESSION_GUID, std::vector<uint8_t>(16));

	WriteIP(response, GA_T::HOST_NET_ADDR, "127.0.0.1", 9002);	// skal - is this bogus ?
	WriteString(response, GA_T::MAP_FILENAME, "Rot_Redistribution05");
	Write2B(response, GA_T::PARAMETERS, 0x0);
	Write4B(response, GA_T::MAP_GAME_ID, 0x050B);
	Write4B(response, GA_T::MAP_INSTANCE_ID, 0x1);
	Write1B(response, GA_T::NON_COMBAT, 0x0);
	Write1B(response, GA_T::BRIEFING_MOVIES_ONLY_FLAG, 0x0);
	Write4B(response, GA_T::FRIENDLY_NAME_MSG_ID, 0x0000AB95);

	send_response(response);
}

void TcpSession::send_go_play_tutorial_response()
{
	auto instance = InstanceRegistry::GetReadyHomeInstance(site_id_);
	if (!instance) {
		Logger::Log("tcp", "[TcpSession] No READY home map instance for go_play_tutorial\n");
		return;
	}

	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::GSC_GO_PLAY;
	uint16_t item_count = 10;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	WriteString(response, GA_T::PLAYER_NAME, player_name);
	WriteIP(response, GA_T::HOST_NET_ADDR, PlayHostFor(*instance), instance->udp_port);
	WriteNBytes(response, GA_T::SESSION_GUID, GuidHexToBytes(session_guid_));
	WriteString(response, GA_T::MAP_FILENAME, "Inception_ALL");
	WriteString(response, GA_T::PARAMETERS, "?Game=TgGame.TgGame_Mission");
	Write4B(response, GA_T::FRIENDLY_NAME_MSG_ID, 22845);
	Write4B(response, GA_T::MAP_GAME_ID, 0x050B);
	Write4B(response, GA_T::MAP_INSTANCE_ID, 0x1);
	Write4B(response, GA_T::ENTRY_BACKGROUND_IMAGE_RES_ID, 5289);
	Write4B(response, GA_T::TASK_FORCE, 0x1);
	WriteIP(response, GA_T::CHAT_NET_ADDR, host_, s_chat_port_);	// skal - NAT support: per-connection srv address instead of global

	send_response(response);
}

void TcpSession::send_marshal_channel_response()
{
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::MARSHAL_CHANNEL;
	uint16_t item_count = 3;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	WriteNBytes(response, GA_T::SESSION_GUID, std::vector<uint8_t>(16));
	Write4B(response, GA_T::VERSION, 4869);
	WriteString(response, GA_T::TEXT_VALUE, player_name);

	send_response(response);
}

void TcpSession::send_go_play_response()
{
	auto instance = InstanceRegistry::GetReadyHomeInstance(site_id_);
	if (!instance) {
		// Spawning the home map happens on demand at login, so the very first
		// player always races the instance load: the client asks for go-play while
		// the instance is still STARTING. Dropping the request here is what left
		// that player staring at a blank loading screen. Park it and let
		// OnHomeMapReady() re-drive it.
		pending_go_play_ = true;
		Logger::Log("tcp",
			"[TcpSession] No READY home map instance for go_play -- request parked "
			"until it loads\n");
		return;
	}
	pending_go_play_ = false;
	send_go_play_to_instance(*instance, home_task_force_);
}

void TcpSession::OnHomeMapReady()
{
	std::vector<std::shared_ptr<TcpSession>> parked;
	{
		std::lock_guard<std::mutex> lock(sessions_mutex_);
		for (auto it = g_sessions_.begin(); it != g_sessions_.end();) {
			auto session = it->second.lock();
			if (!session) {
				it = g_sessions_.erase(it);
				continue;
			}
			if (session->pending_go_play_) parked.push_back(session);
			++it;
		}
	}

	for (const auto& session : parked) {
		// Per session: a parked player must land in a hub of their own site, not in
		// whichever instance happened to become READY first.
		auto instance = InstanceRegistry::GetReadyHomeInstance(session->site_id_);
		if (!instance) continue;
		Logger::Log("tcp",
			"[TcpSession] home map is READY -- sending the parked go_play (%s, site %d)\n",
			session->player_name.c_str(), session->site_id_);
		session->pending_go_play_ = false;
		session->send_go_play_to_instance(*instance, session->home_task_force_);
	}
}

// Where this client should connect for an instance.
//
// A local instance (node 0) is reachable at the master, and host_ already holds
// the per-session NAT-aware address for that. A remote node's instance is only
// reachable at that node's advertised address -- writing host_ for it would point
// the client at the master, which is exactly the bug that makes a second region
// unusable.
std::string TcpSession::PlayHostFor(const InstanceInfo& inst) const
{
	if (inst.node_id != 0) {
		const std::string addr = NodeRegistry::AddressOf(inst.node_id);
		if (!addr.empty() && NetAddress::IsIPv4Literal(addr)) return addr;
		if (!addr.empty()) {
			// WriteIP splits on '.' and std::stoi's each token, so a hostname here
			// would throw and take the master down. Falling back keeps the packet
			// well formed; the player then fails to connect, which is visible,
			// instead of the control server dying, which is not.
			Logger::Log("tcp",
				"[TcpSession] instance=%lld is on node %d whose address '%s' is not a "
				"resolved IPv4 -- sending the local address; players will not reach "
				"that instance\n",
				(long long)inst.instance_id, inst.node_id, addr.c_str());
		}
		Logger::Log("tcp",
			"[TcpSession] instance=%lld lives on node %d, which advertises no address "
			"-- falling back to the master's address, the client will not reach it\n",
			(long long)inst.instance_id, inst.node_id);
	}
	return host_;
}

void TcpSession::send_go_play_to_instance(const InstanceInfo& target, int task_force)
{
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::GSC_GO_PLAY;
	uint16_t item_count = 13;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	// Resolve map metadata from the preloaded map_game_info registry. Falls
	// back to the legacy hardcoded HQ values if the map isn't in the table
	// (NULL map_name rows, manually-added maps, etc.) — preserves the old
	// behavior for any unseeded map.
	uint32_t friendly_name_msg_id          = 22845;   // Commonwealth HQ (legacy fallback)
	uint32_t map_game_id                   = 0x050B;  // legacy fallback
	uint32_t entry_background_image_res_id = 5716;    // legacy fallback
	if (auto info = MapGameInfo::LookupByName(target.map_name)) {
		friendly_name_msg_id          = info->friendly_name_msg_id;
		map_game_id                   = info->map_game_id;
		entry_background_image_res_id = info->entry_background_image_res_id;
	} else {
		Logger::Log("tcp", "[TcpSession] send_go_play_to_instance: no map_game_info row "
			"for map_name='%s'; falling back to HQ defaults\n", target.map_name.c_str());
	}

	WriteString(response, GA_T::PLAYER_NAME, player_name);
	WriteIP(response, GA_T::HOST_NET_ADDR, PlayHostFor(target), target.udp_port);
	WriteNBytes(response, GA_T::SESSION_GUID, GuidHexToBytes(session_guid_));
	WriteString(response, GA_T::MAP_FILENAME, target.map_name);
	WriteString(response, GA_T::PARAMETERS, "?Game=" + target.game_mode);
	Write4B(response, GA_T::FRIENDLY_NAME_MSG_ID, friendly_name_msg_id);
	Write4B(response, GA_T::MAP_GAME_ID, map_game_id);
	Write4B(response, GA_T::MAP_INSTANCE_ID, static_cast<uint32_t>(target.instance_id));
	Write4B(response, GA_T::ENTRY_BACKGROUND_IMAGE_RES_ID, entry_background_image_res_id);
	Write4B(response, GA_T::TASK_FORCE, static_cast<uint32_t>(task_force));
	WriteIP(response, GA_T::CHAT_NET_ADDR, host_, s_chat_port_);	// skal - NAT support: per-connection srv address instead of global

	const uint32_t profile_id = selected_profile_id_ != 0 ? selected_profile_id_ : GA_G::PROFILE_ID_ASSAULT;
	const auto& class_config = GetClassConfig(profile_id);
	const uint32_t class_msg_id = ResolveClassMsgId(profile_id, 22976, "GSC_GO_PLAY");
	Write4B(response, GA_T::CLASS_TYPE_VALUE_ID, class_config.classTypeValueId);
	Write4B(response, GA_T::CLASS_MSG_ID, class_msg_id);

	send_response(response);
	Logger::Log("tcp", "[TcpSession] Sent GSC_GO_PLAY → instance=%lld map=%s game_id=%u name_msg=%u bg_res=%u class_type=%u class_msg=%u tf=%d for %s\n",
		(long long)target.instance_id, target.map_name.c_str(),
		map_game_id, friendly_name_msg_id, entry_background_image_res_id,
		class_config.classTypeValueId, class_msg_id, task_force, session_guid_.c_str());
}

void TcpSession::send_instance_ready_response()
{
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::MATCH_LAUNCH_TIMEOUT;
	uint16_t item_count = 2;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	Write4B(response, GA_T::CALLER_ID, 0x0);
	Write4B(response, GA_T::MSG_ID, 33528);

	send_response(response);
}


void TcpSession::send_character_list_response()
{
	auto characters = PlayerSessionStore::GetCharactersByUserId(user_id_);

	// Collect equipped cosmetics (helmet, suit, dyes, trail) for all characters.
	struct CosmeticEntry { uint32_t char_id; int item_id; int slot_value_id; };
	std::vector<CosmeticEntry> cosmetics;
	for (const auto& c : characters) {
		auto devices = PlayerSessionStore::GetDevicesForCharacter(c.id, c.current_item_profile_id);
		for (const auto& d : devices) {
			if (d.item_id > 0)
				cosmetics.push_back({ static_cast<uint32_t>(c.id), d.item_id, d.slot_value_id });
		}
	}

	// Head-morph poses, decoded from the (node index, weight) uint32 pairs the
	// client sent at creation. TgUICharacterSelectScene.UpdateCustomModel feeds
	// these to the preview model via PopulateCurrentMorphSettings — the skin
	// tone rides along with them (the head menu's colour sliders are morph
	// nodes: EHeadMorphGroups has HMG_Colors / HMG_HairColors), which is why
	// the assembly's SkinToneParameterId alone can't carry it.
	struct MorphEntry { uint32_t char_id; uint32_t node_index; uint32_t weight; };
	std::vector<MorphEntry> morphs;
	for (const auto& c : characters) {
		const size_t pairs = c.morph_data.size() / 8;
		for (size_t i = 0; i < pairs; ++i) {
			uint32_t idx = 0, weight = 0;
			std::memcpy(&idx,    c.morph_data.data() + i * 8,     4);
			std::memcpy(&weight, c.morph_data.data() + i * 8 + 4, 4);
			morphs.push_back({ static_cast<uint32_t>(c.id), idx, weight });
		}
	}

	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::GSC_CHARACTER_LIST;
	uint16_t item_count = 4;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	WriteString(response, GA_T::PLAYER_NAME, player_name.c_str());

	append(response, GA_T::DATA_SET & 0xFF, GA_T::DATA_SET >> 8);
	append(response, static_cast<uint8_t>(characters.size() & 0xFF),
	                 static_cast<uint8_t>(characters.size() >> 8));

	for (const auto& c : characters) {
		append(response, 0x0E, 0x00);  // inner item count = 14
		Write4B(response, GA_T::CHARACTER_ID,               static_cast<uint32_t>(c.id));
		Write4B(response, GA_T::CHARACTER_LEVEL,            0x32);
		Write4B(response, GA_T::CURRENT_LEVEL,              0x32);
		Write4B(response, GA_T::FORCED_CHARACTER_LEVEL,     0x32);
		Write4B(response, GA_T::PROFILE_ID,                 c.profile_id);
		Write4B(response, GA_T::CLASS_TYPE_VALUE_ID,        GetClassConfig(c.profile_id).classTypeValueId);
		Write4B(response, GA_T::HEAD_ASM_ID,                c.head_asm_id);
		Write4B(response, GA_T::HAIR_ASM_ID,                c.hair_asm_id);
		Write4B(response, GA_T::GENDER_TYPE_VALUE_ID,       c.gender_type_value_id);
		// Per-character "Location" label (CharacterSelectEntry.cseLocation). We
		// don't track a last-played map, so send empty rather than a placeholder.
		WriteString(response, GA_T::MAP_NAME,               "");
		Write4B(response, GA_T::XP_VALUE,                   0xbbddc);
		Write4B(response, GA_T::SKILL_GROUP_SET_ID,         GetClassConfig(c.profile_id).skillGroupSetId);
		Write4B(response, GA_T::SKIN_MATERIAL_PARAMETER_ID, c.skin_mat_param_id);
		Write4B(response, GA_T::EYE_MATERIAL_PARAMETER_ID,  c.eye_mat_param_id);
	}

	append(response, GA_T::DATA_SET_PLAYER_INVENTORY & 0xFF, GA_T::DATA_SET_PLAYER_INVENTORY >> 8);
	append(response, static_cast<uint8_t>(cosmetics.size() & 0xFF),
	                 static_cast<uint8_t>(cosmetics.size() >> 8));
	for (const auto& entry : cosmetics) {
		append(response, 0x03, 0x00);  // 3 fields per record: CHARACTER_ID, ITEM_ID, EQUIPPED_SLOT_VALUE_ID
		Write4B(response, GA_T::CHARACTER_ID,           entry.char_id);
		Write4B(response, GA_T::ITEM_ID,                static_cast<uint32_t>(entry.item_id));
		Write4B(response, GA_T::EQUIPPED_SLOT_VALUE_ID, static_cast<uint32_t>(entry.slot_value_id));
	}

	append(response, GA_T::DATA_SET_CHAR_MORPH_SETTINGS & 0xFF, GA_T::DATA_SET_CHAR_MORPH_SETTINGS >> 8);
	append(response, static_cast<uint8_t>(morphs.size() & 0xFF),
	                 static_cast<uint8_t>(morphs.size() >> 8));
	for (const auto& m : morphs) {
		append(response, 0x03, 0x00);  // 3 fields: CHARACTER_ID, MORPH_NODE_INDEX, MORPH_NODE_WEIGHT
		Write4B(response, GA_T::CHARACTER_ID,      m.char_id);
		Write4B(response, GA_T::MORPH_NODE_INDEX,  m.node_index);
		Write4B(response, GA_T::MORPH_NODE_WEIGHT, m.weight);
	}

	send_response(response);
}

void TcpSession::send_character_list_response_mock()
{
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::GSC_CHARACTER_LIST;
	uint16_t item_count = 3;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	WriteString(response, GA_T::PLAYER_NAME, player_name.c_str());

	// ==== arrayofenumblockarrays (010C) ====
	append(response, GA_T::DATA_SET & 0xFF, GA_T::DATA_SET >> 8);
	append(response, 0x04, 0x00);        // count elements

	// ASSAULT
	append(response, 0x0C, 0x00);  // inner item count
	Write4B(response, GA_T::CHARACTER_ID, 0x2AC950);
	Write4B(response, GA_T::CHARACTER_LEVEL, 0x32);
	Write4B(response, GA_T::CURRENT_LEVEL, 0x32);
	Write4B(response, GA_T::FORCED_CHARACTER_LEVEL, 0x32);
	Write4B(response, GA_T::PROFILE_ID, GA_G::PROFILE_ID_ASSAULT);
	Write4B(response, GA_T::CLASS_TYPE_VALUE_ID, GetClassConfig(GA_G::PROFILE_ID_ASSAULT).classTypeValueId);
	Write4B(response, GA_T::HEAD_ASM_ID, GA_G::HEAD_ASM_ID_TROLL);
	Write4B(response, GA_T::HAIR_ASM_ID, 0x85D);
	Write4B(response, GA_T::GENDER_TYPE_VALUE_ID, 0x355);
	WriteString(response, GA_T::MAP_NAME, "Scramble: Tetra Pier");
	Write4B(response, GA_T::XP_VALUE, 0xbbddc);
	Write4B(response, GA_T::SKILL_GROUP_SET_ID, GA_G::SKILL_GROUP_SET_ID_ASSAULT);

	// MEDIC
	append(response, 0x0C, 0x00);  // inner item count
	Write4B(response, GA_T::CHARACTER_ID, 0x0000f69c);
	Write4B(response, GA_T::CHARACTER_LEVEL, 0x32);
	Write4B(response, GA_T::CURRENT_LEVEL, 0x32);
	Write4B(response, GA_T::FORCED_CHARACTER_LEVEL, 0x32);
	Write4B(response, GA_T::PROFILE_ID, GA_G::PROFILE_ID_MEDIC);
	Write4B(response, GA_T::CLASS_TYPE_VALUE_ID, GetClassConfig(GA_G::PROFILE_ID_MEDIC).classTypeValueId);
	Write4B(response, GA_T::HEAD_ASM_ID, GA_G::HEAD_ASM_ID_TROLL);
	Write4B(response, GA_T::HAIR_ASM_ID, 0x85D);
	Write4B(response, GA_T::GENDER_TYPE_VALUE_ID, 0x355);
	WriteString(response, GA_T::MAP_NAME, "Commonwealth HQ");
	Write4B(response, GA_T::XP_VALUE, 0xbbddc);
	Write4B(response, GA_T::SKILL_GROUP_SET_ID, GA_G::SKILL_GROUP_SET_ID_MEDIC);

	// RECON
	append(response, 0x0C, 0x00);  // inner item count
	Write4B(response, GA_T::CHARACTER_ID, 0x2AC950);
	Write4B(response, GA_T::CHARACTER_LEVEL, 0x32);
	Write4B(response, GA_T::CURRENT_LEVEL, 0x32);
	Write4B(response, GA_T::FORCED_CHARACTER_LEVEL, 0x32);
	Write4B(response, GA_T::PROFILE_ID, GA_G::PROFILE_ID_RECON);
	Write4B(response, GA_T::CLASS_TYPE_VALUE_ID, GetClassConfig(GA_G::PROFILE_ID_RECON).classTypeValueId);
	Write4B(response, GA_T::HEAD_ASM_ID, GA_G::HEAD_ASM_ID_TROLL);
	Write4B(response, GA_T::HAIR_ASM_ID, 0x85D);
	Write4B(response, GA_T::GENDER_TYPE_VALUE_ID, 0x355);
	WriteString(response, GA_T::MAP_NAME, "Scramble: Tetra Pier");
	Write4B(response, GA_T::XP_VALUE, 0xbbddc);
	Write4B(response, GA_T::SKILL_GROUP_SET_ID, GA_G::SKILL_GROUP_SET_ID_RECON);

	// ROBO
	append(response, 0x0C, 0x00);  // inner item count
	Write4B(response, GA_T::CHARACTER_ID, 0x2AC950);
	Write4B(response, GA_T::CHARACTER_LEVEL, 0x32);
	Write4B(response, GA_T::CURRENT_LEVEL, 0x32);
	Write4B(response, GA_T::FORCED_CHARACTER_LEVEL, 0x32);
	Write4B(response, GA_T::PROFILE_ID, GA_G::PROFILE_ID_ROBOTIC);
	Write4B(response, GA_T::CLASS_TYPE_VALUE_ID, GetClassConfig(GA_G::PROFILE_ID_ROBOTIC).classTypeValueId);
	Write4B(response, GA_T::HEAD_ASM_ID, GA_G::HEAD_ASM_ID_TROLL);
	Write4B(response, GA_T::HAIR_ASM_ID, 0x85D);
	Write4B(response, GA_T::GENDER_TYPE_VALUE_ID, 0x355);
	WriteString(response, GA_T::MAP_NAME, "alsdfslfjlj");
	Write4B(response, GA_T::XP_VALUE, 0xbbddc);
	Write4B(response, GA_T::SKILL_GROUP_SET_ID, GA_G::SKILL_GROUP_SET_ID_ROBOTIC);

	append(response, GA_T::DATA_SET_PLAYER_INVENTORY & 0xFF, GA_T::DATA_SET_PLAYER_INVENTORY >> 8);
	append(response, 0x00, 0x00);        // count elements

	send_response(response);
}

void TcpSession::send_character_list_queue_response()
{
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::GSC_CHARACTER_LIST;
	uint16_t item_count = 3;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	Write4B(response, GA_T::MIN_WAIT_SEC, 0x04567);
	Write4B(response, GA_T::ACTIVE_POSITION, 0x11);
	Write4B(response, GA_T::ENTRY_NUMBER, 0x19);

	send_response(response);
}


void TcpSession::send_login_response_for(const std::string& response_player_name,
                                         const std::string& response_session_guid,
                                         bool success,
                                         const char* error_text,
                                         uint32_t error_msg_id)
{
	std::vector<uint8_t> response;

	// MSG_ID is what the client actually displays on failure (FinishLogin's
	// error path Translates it); ERROR_TEXT/DESC are not shown by the login menu.
	const bool write_msg_id = error_text && error_msg_id != 0;

	uint16_t packet_type = GA_U::GSC_USER_LOGIN_RESPONSE;
	uint16_t item_count = error_text ? 12 : 9;
	if (write_msg_id) item_count += 1;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	Write1B(response,     GA_T::SUCCESS, success ? 1 : 0);
	WriteNBytes(response, GA_T::SESSION_GUID, GuidHexToBytes(response_session_guid));
	Write4B(response,     GA_T::GAME_BITS, 0x0000000F);
	Write2B(response,     GA_T::NET_ACCESS_FLAGS, 0xF3F8);
	Write4B(response,     GA_T::AFK_TIMEOUT_SEC, 0x00000384);
	WriteNBytes(response, GA_T::DISPLAY_EULA_FLAG, {0x01, 0x00, 0x6E});
	WriteString(response, GA_T::PLAYER_NAME, response_player_name.c_str());

	// The site list. The client renders one row per entry in its region selector
	// and echoes the chosen id back as SYS_SITE_ID on the next login.
	{
		std::vector<SiteEntryConfig> enabled;
		for (const auto& site : g_site_config.Sites()) {
			if (site.enabled && site.id > 0) enabled.push_back(site);
		}
		if (enabled.empty()) enabled.push_back(SiteEntryConfig{2, 41483, "Europe", true});

		append(response, GA_T::DATA_SET & 0xFF, GA_T::DATA_SET >> 8);
		append(response, static_cast<uint8_t>(enabled.size() & 0xFF),
		              static_cast<uint8_t>((enabled.size() >> 8) & 0xFF));   // item count
		for (const auto& site : enabled) {
			append(response, 0x02, 0x00);   // 2 fields per item
			Write4B(response, GA_T::SYS_SITE_ID, static_cast<uint32_t>(site.id));
			Write4B(response, GA_T::NAME_MSG_ID, static_cast<uint32_t>(site.name_msg_id));
		}
	}

	append(response, GA_T::DATA_SET_MAP_CONFIGS & 0xFF, GA_T::DATA_SET_MAP_CONFIGS >> 8);
	append(response, 0x01, 0x00);    // 1 item

	append(response, 0x02, 0x00);  // inner item count
	Write4B(response, GA_T::MAP_GAME_ID, 0x0000046B);
	Write4B(response, GA_T::FRIENDLY_NAME_MSG_ID, 0x0000AB95);

	if (error_text) {
		Write4B(response, GA_T::ERROR_CODE, 1);
		WriteString(response, GA_T::ERROR_TEXT, error_text);
		WriteString(response, GA_T::ERROR_DESC, error_text);
	}
	if (write_msg_id) {
		Write4B(response, GA_T::MSG_ID, error_msg_id);
	}

	send_response(response);
}

void TcpSession::send_login_rejected_response(const char* error_text, uint32_t msg_id)
{
	send_login_response_for("", "00000000000000000000000000000000", false, error_text, msg_id);
}

void TcpSession::send_login_response()
{
	send_login_response_for(player_name, session_guid_);
}

// ===========================================================================
// User moderation — login-bug spoof, live-kick, online snapshot.
// ===========================================================================

void TcpSession::ApplyBanSpoof() {
	if (s_ban_spoof_mode_ == "garbage") {
		std::vector<uint8_t> garbage(32);
		for (auto& b : garbage) b = static_cast<uint8_t>(std::rand() & 0xFF);
		enqueue_write(std::move(garbage));
		close_after_login_rejection();
		return;
	}
	// "silent" (default): do nothing. The TcpSession sits idle in do_read.
	// The client's own ~10s read timeout fires and surfaces "Unable to
	// connect to server" — matches the historical login-bug surface.
	if (s_ban_spoof_fallback_close_sec_ > 0) {
		auto self = shared_from_this();
		auto t = std::make_shared<asio::steady_timer>(io_ctx_);
		t->expires_after(std::chrono::seconds(s_ban_spoof_fallback_close_sec_));
		t->async_wait([self, t](std::error_code ec) {
			if (!ec) self->close_after_login_rejection();
		});
	}
}

void TcpSession::send_kick_to_bogus_map() {
	// Slim sibling of send_go_play_response() — same opcode + the minimum
	// set of fields the client expects on a GO_PLAY frame, but the map
	// name is one no client will resolve. Client tries to switch maps,
	// fails, and falls into its local disconnect path (which closes the
	// control TCP socket → existing do_read error branch sweeps the rest).
	std::vector<uint8_t> response;

	uint16_t packet_type = GA_U::GSC_GO_PLAY;
	uint16_t item_count = 2;

	append(response, packet_type & 0xFF, packet_type >> 8);
	append(response, item_count & 0xFF, item_count >> 8);

	WriteIP(response, GA_T::HOST_NET_ADDR, "999.999.999.999", 0);
	WriteString(response, GA_T::MAP_FILENAME, "Login_FreeAgent");


	send_response(response);

	Logger::Log("ban", "[ban] kick guid=%s user_id=%lld name=%s ip=%s\n",
		session_guid_.c_str(), (long long)user_id_,
		player_name.c_str(), ip_address_.c_str());
}

void TcpSession::arm_kick_fallback_timer() {
	if (s_kick_fallback_close_sec_ <= 0) return;
	auto self = shared_from_this();
	auto t = std::make_shared<asio::steady_timer>(io_ctx_);
	t->expires_after(std::chrono::seconds(s_kick_fallback_close_sec_));
	t->async_wait([self, t](std::error_code ec) {
		if (!ec) self->close_after_login_rejection();
	});
}

int TcpSession::KickSessionsForUser(int64_t user_id) {
	if (user_id <= 0) return 0;
	// Snapshot under lock — we'll mutate session state through
	// MatchmakingService / write the socket outside the lock.
	std::vector<std::shared_ptr<TcpSession>> targets;
	{
		std::lock_guard<std::mutex> lock(sessions_mutex_);
		for (auto& [guid, weak] : g_sessions_) {
			auto s = weak.lock();
			if (s && s->user_id_ == user_id) targets.push_back(s);
		}
	}
	for (auto& s : targets) {
		MatchmakingService::RemovePlayer(s->session_guid_);
		s->send_kick_to_bogus_map();
		s->arm_kick_fallback_timer();
	}
	return (int)targets.size();
}

int TcpSession::KickSessionsForIp(const std::string& ip) {
	if (ip.empty()) return 0;
	std::vector<std::shared_ptr<TcpSession>> targets;
	{
		std::lock_guard<std::mutex> lock(sessions_mutex_);
		for (auto& [guid, weak] : g_sessions_) {
			auto s = weak.lock();
			if (!s) continue;
			// ip_address_ is "1.2.3.4:port" — match the host octet quad,
			// not the port.
			if (s->ip_address_.rfind(ip + ":", 0) == 0) targets.push_back(s);
		}
	}
	for (auto& s : targets) {
		MatchmakingService::RemovePlayer(s->session_guid_);
		s->send_kick_to_bogus_map();
		s->arm_kick_fallback_timer();
	}
	return (int)targets.size();
}

void TcpSession::ForEachLiveSession(const std::function<void(const OnlineSnapshot&)>& visit) {
	std::vector<OnlineSnapshot> snaps;
	{
		std::lock_guard<std::mutex> lock(sessions_mutex_);
		for (auto& [guid, weak] : g_sessions_) {
			auto s = weak.lock();
			if (!s) continue;
			OnlineSnapshot snap;
			snap.session_guid = s->session_guid_;
			snap.user_id      = s->user_id_;
			snap.username     = s->player_name;
			const std::string& ipp = s->ip_address_;
			auto colon = ipp.find(':');
			snap.ip = (colon == std::string::npos) ? ipp : ipp.substr(0, colon);
			snap.instance_id  = s->assigned_instance_id_;
			snap.login_at     = s->session_login_at_;
			snaps.push_back(std::move(snap));
		}
	}
	for (const auto& s : snaps) visit(s);
}
