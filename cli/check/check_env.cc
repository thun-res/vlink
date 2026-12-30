/*
 * Copyright (C) 2026 by Thun Lu. All rights reserved.
 * Author: Thun Lu <thun.lu@zohomail.cn>
 * Repo:   https://github.com/thun-res/vlink
 *  _    __   __      _           __
 * | |  / /  / /     (_) ____    / /__
 * | | / /  / /     / / / __ \  / //_/
 * | |/ /  / /___  / / / / / / / ,<
 * |___/  /_____/ /_/ /_/ /_/ /_/|_|
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "./check_common.h"

struct EnvInfo final {
  std::string env_key;
  std::string env_value;
  std::string description;
  bool has_set{false};
};

int check_env(bool available_case, const std::string& prefix) {
  std::vector<EnvInfo> env_list = {
      {"VLINK_PROTO_DIR", "", "Search directory for .proto schemas.", false},
      {"VLINK_FBS_DIR", "", "Search directory for .fbs schemas.", false},
      {"VLINK_SCHEMA_PLUGIN", "", "Plugin that loads Protobuf and FlatBuffers schemas.", false},
      {"VLINK_TMP_DIR", "", "Temporary file directory.", false},
      {"VLINK_LOCK_DIR", "", "Singleton lock file directory.", false},
      {"VLINK_MEMORY_LEVEL", "", "Memory pool level (0 disables pooling, 1..9 tune capacity, default 3).", false},
      {"VLINK_MEMORY_PREALLOC", "", "Set to 1 to preallocate all tiers when the memory pool is created.", false},
      {"VLINK_MEMORY_BATCH_SIZE", "", "Blocks per free-list transfer (default 16).", false},
      {"VLINK_MEMORY_LAZY_SCALE", "", "Set to 1 to scale memory pool growth by tier capacity.", false},
      {"VLINK_PLUGIN_DIR", "", "Search directory for dynamic plugins.", false},
      {"VLINK_CLOCK_PLUGIN", "", "Logical clock backend: system (default), sim, or ClockPluginInterface library.",
       false},
      {"VLINK_CLOCK_CONFIG", "", "Configuration string forwarded to ClockPluginInterface::init().", false},
      {"VLINK_CLOCK_RATE", "", "Initial simulation clock rate multiplier when VLINK_CLOCK_PLUGIN=sim.", false},
      {"VLINK_CLOCK_PAUSED", "", "Set to 1 to start paused when VLINK_CLOCK_PLUGIN=sim.", false},
      {"VLINK_CLOCK_START_NS", "", "Initial simulation timestamp in nanoseconds when VLINK_CLOCK_PLUGIN=sim.", false},
      {"VLINK_TRANSPORT_PLUGINS", "", "Use auto for on-demand loading, none to disable, or a preload list.", false},
      {"VLINK_URL_PLUGINS", "", "Fallback when VLINK_TRANSPORT_PLUGINS is unset or empty.", false},
      {"VLINK_URL_REMAP", "", "JSON file with URL rewrite rules.", false},

      {"VLINK_LOG_LEVEL", "", "Global log level (TRACE=0, DEBUG=1, INFO=2, WARN=3, ERROR=4, FATAL=5, OFF=6).", false},
      {"VLINK_LOG_CONSOLE_LEVEL", "", "Log level for console output.", false},
      {"VLINK_LOG_FILE_LEVEL", "", "Log level for file output and custom logger plugins.", false},
      {"VLINK_LOG_CONSOLE_UNORDER", "", "Set to 1 to allow unordered console output.", false},
      {"VLINK_LOG_CONSOLE_FMT", "", "Console format (0=minimal, 1=extended).", false},
      {"VLINK_LOG_DIR", "", "Log root directory. Each application has its own subdirectory.", false},
      {"VLINK_LOG_PID_ENABLE", "", "Set to 1 to keep a separate log directory for each process ID.", false},
      {"VLINK_LOG_UTC_ENABLE", "", "Set to 1 for UTC log timestamps.", false},
      {"VLINK_LOG_MAX_SIZE", "", "Maximum log file size in bytes (default 10 MiB).", false},
      {"VLINK_LOG_MAX_COUNT", "", "Timestamped files to keep (1..10000) or fixed-name backups (0..200000).", false},
      {"VLINK_LOG_FLUSH_DELAY", "", "Flush interval in ms (default 500, 0 flushes every record).", false},
      {"VLINK_LOG_PLUGIN", "", "Custom logger plugin base name, without a library prefix or suffix.", false},
      {"VLINK_LOG_STORE_STRATEGY", "", "Rotated log names are timestamped (default) or fixed (1).", false},
      {"VLINK_LOG_OPEN_APPEND", "", "Set to 1 to append to the latest log at startup.", false},
      {"VLINK_LOG_BLOCK_SYNC", "", "Set to 1 to block on a full queue. Errors and fatal records always block.", false},
      {"VLINK_LOG_WRITE_DEPTH", "", "Async log queue capacity in records (default 8192).", false},

      {"VLINK_BAG_PATH", "", "Record published messages and field updates to a .vdb or .vcap path.", false},
      {"VLINK_BAG_TAG", "", "Recording session tag (default Empty).", false},
      {"VLINK_BAG_DRIVE_CLOCK", "", "Set to 1 so BagReader playback drives vlink::Clock in simulation mode.", false},

      {"VLINK_DISCOVERY_DISABLE", "", "Set to 1 to disable cross-process discovery reporting.", false},
      {"VLINK_DISCOVERY_NATIVE", "", "Set to 1 for loopback-only discovery multicast.", false},
      {"VLINK_DISCOVERY_NATIVE_IP", "", "Fallback for VLINK_DDS_NATIVE_IP (default 127.0.0.1).", false},
      {"VLINK_DISCOVERY_IP", "", "Local IPv4 list for discovery multicast (comma or space separated).", false},
      {"VLINK_DISCOVERY_DOMAIN", "", "Discovery domain (0..255, default 0). Peers must match.", false},
      {"VLINK_PROFILER_ENABLE", "", "CPU profiler switch (0=off, 1=on). Default set at build time.", false},
      {"VLINK_QOS_CONFIG", "", "Path to the VLink QoS profile file.", false},

#ifdef VLINK_SUPPORT_INTRA
      {"VLINK_INTRA_BIND", "", "Use this transport for intra:// URLs.", false},
#endif

#if defined(VLINK_SUPPORT_DDS) || defined(VLINK_SUPPORT_DDSC) || defined(VLINK_SUPPORT_DDSR)
      {"VLINK_DDS_BIND", "", "Backend for dds:// URLs (dds/ddsf, ddsc, or ddsr).", false},
      {"VLINK_DDS_DEBUG", "", "Set to 1 for verbose DDS backend logs (default 0).", false},
      {"VLINK_DDS_EVENT_QOS", "", "Default QoS profile name for DDS Publisher/Subscriber nodes.", false},
      {"VLINK_DDS_METHOD_QOS", "", "Default QoS profile name for DDS Client/Server nodes.", false},
      {"VLINK_DDS_FIELD_QOS", "", "Default QoS profile name for DDS Setter/Getter nodes.", false},
      {"VLINK_DDS_DOMAIN", "", "DDS domain id for this process (valid range 0-232).", false},
      {"VLINK_DDS_IP", "", "Unicast IPv4 list advertised by DDS discovery (comma or space separated).", false},
      {"VLINK_DDS_NATIVE_IP", "", "Native-mode DDS IP. Falls back to VLINK_DISCOVERY_NATIVE_IP.", false},
      {"VLINK_DDS_IP_FILTER", "", "Set to 1 to keep only local addresses from VLINK_DDS_IP.", false},
      {"VLINK_DDS_MULTICAST_IP", "", "Discovery multicast IP list (ddsc only checks whether it is set).", false},
      {"VLINK_DDS_PEER", "", "Initial DDS discovery peers (comma or space separated).", false},
      {"VLINK_DDS_BUF", "", "DDS socket send/recv buffer size hint in bytes.", false},
      {"VLINK_DDS_MTU", "", "Maximum DDS payload size in bytes before fragmentation.", false},
      {"VLINK_DDS_UDP", "", "DDS UDP transport (1=on, default 1).", false},
      {"VLINK_DDS_TCP", "", "DDS TCP transport (1=on, default 0).", false},
      {"VLINK_DDS_SHM", "", "DDS shared-memory transport (1=on, default 0).", false},
      {"VLINK_DDS_NOBLOCK", "", "Enables non-blocking DDS sends (default 0).", false},
      {"VLINK_DDS_LESS_MEMORY", "", "Set to 1 to reduce DDS memory use at the cost of throughput.", false},
#endif

#ifdef VLINK_SUPPORT_DDS
      {"VLINK_FASTDDS_QOS_FILE", "", "Path to a Fast-DDS XML QoS profile file.", false},
#endif

#ifdef VLINK_SUPPORT_DDSC
      {"VLINK_CYCLONEDDS_URI", "", "Cyclone DDS config URI (file://..., <CycloneDDS>... inline XML).", false},
#endif

#ifdef VLINK_SUPPORT_SHM
      {"VLINK_SHM_DEBUG", "", "When set to 1 enables verbose logs in the SHM / iceoryx factory.", false},
      {"VLINK_SHM_DEPTH", "", "Queue depth used when creating iceoryx publishers / subscribers.", false},
#endif

#ifdef VLINK_SUPPORT_SHM2
      {"VLINK_SHM2_DEBUG", "", "When set to 1 enables verbose logs in the SHM2 / iceoryx2 factory.", false},
      {"VLINK_SHM2_DEPTH", "", "Queue depth used when creating iceoryx2 publishers / subscribers.", false},
      {"VLINK_SHM2_CONFIG", "", "Path to the iceoryx2 TOML configuration file.", false},
      {"VLINK_SHM2_NOTIFY_EVERY", "", "Notify once per N published messages (default 1).", false},
#endif

#ifdef VLINK_SUPPORT_ZENOH
      {"VLINK_ZENOH_CONFIG", "", "Path to the Zenoh JSON5 session configuration file.", false},
      {"VLINK_ZENOH_DEBUG", "", "Set to 1 for zenoh-c debug logs (default 0).", false},
      {"VLINK_ZENOH_DOMAIN", "", "Zenoh domain id (numeric, used to scope key expressions).", false},
      {"VLINK_ZENOH_MODE", "", "Zenoh session mode: peer / client / router (default peer).", false},
      {"VLINK_ZENOH_IP", "", "Zenoh peer IP list expanded to connect endpoints (comma or space separated).", false},
      {"VLINK_ZENOH_PEER", "", "Initial peer endpoint list (comma or space separated, e.g. tcp/host:7447).", false},
      {"VLINK_ZENOH_LISTEN", "", "Zenoh listen endpoints (comma or space separated).", false},
      {"VLINK_ZENOH_MULTICAST", "", "Zenoh multicast scout address (default 239.255.0.100).", false},
      {"VLINK_ZENOH_MULTICAST_IF", "", "Network interface used for Zenoh multicast scouting.", false},
      {"VLINK_ZENOH_MULTICAST_TTL", "", "TTL for Zenoh multicast scouting packets.", false},
      {"VLINK_ZENOH_GOSSIP", "", "When set to 1 enables Zenoh gossip discovery (default 0).", false},
      {"VLINK_ZENOH_RX_BUF", "", "Zenoh receive buffer size hint in bytes.", false},
      {"VLINK_ZENOH_MAX_MSG", "", "Maximum Zenoh message size in bytes before fragmentation.", false},
      {"VLINK_ZENOH_TX_QUEUE_DATA", "", "Zenoh data send queue depth.", false},
      {"VLINK_ZENOH_TX_QUEUE_RT", "", "Zenoh real-time send queue depth.", false},
      {"VLINK_ZENOH_LOWLATENCY", "", "When set to 1 enables Zenoh low-latency tuning (default 0).", false},
      {"VLINK_ZENOH_QOS", "", "When set to 1 enables Zenoh QoS network priorities (default 1).", false},
      {"VLINK_ZENOH_COMPRESSION", "", "When set to 1 enables Zenoh payload compression (default 0).", false},
      {"VLINK_ZENOH_TIMESTAMPS", "", "When set to 1 attaches HLC timestamps to Zenoh samples (default 0).", false},
      {"VLINK_ZENOH_BATCH_ENABLED", "", "Zenoh batch publishing (true by default).", false},
      {"VLINK_ZENOH_BATCH_TIME_LIMIT_MS", "", "Zenoh batch coalescing window in milliseconds (default 1).", false},
      {"VLINK_ZENOH_ALLOWED_LOCALITY", "", "Allowed origin (local, remote, or any). Requires the unstable API.", false},
      {"VLINK_ZENOH_EVENT_QOS", "", "Default QoS profile name for Zenoh Publisher/Subscriber nodes.", false},
      {"VLINK_ZENOH_METHOD_QOS", "", "Default QoS profile name for Zenoh Client/Server nodes.", false},
      {"VLINK_ZENOH_FIELD_QOS", "", "Default QoS profile name for Zenoh Setter/Getter nodes.", false},
      {"VLINK_ZENOH_SHM", "", "Set to 1 for Zenoh SHM. Requires zenoh-c with SHM and unstable APIs.", false},
      {"VLINK_ZENOH_SHM_MODE", "", "Zenoh SHM provider init mode: 'init' (default, eager) / 'lazy'.", false},
      {"VLINK_ZENOH_SHM_SIZE", "", "Zenoh shared-memory pool size (B/K/M/G).", false},
      {"VLINK_ZENOH_SHM_THRESHOLD", "", "Minimum message size in bytes for automatic Zenoh SHM use.", false},
      {"VLINK_ZENOH_SHM_LOAN_THRESHOLD", "", "Minimum SHM loan size (default 8192 bytes, accepts B/K/M/G).", false},
      {"VLINK_ZENOH_SHM_BLOCKING", "", "Set to 1 to wait for memory when the Zenoh SHM loan pool is full.", false},
#endif

#ifdef VLINK_SUPPORT_MQTT
      {"VLINK_MQTT_BROKER", "", "MQTT broker endpoint (default tcp://localhost:1883; credentials redacted).", false},
      {"VLINK_MQTT_CLIENT_ID", "", "MQTT exact client ID (auto-generated when unset).", false},
      {"VLINK_MQTT_USERNAME", "", "MQTT broker authentication username.", false},
      {"VLINK_MQTT_PASSWORD", "", "MQTT broker authentication password (redacted in output).", false},
      {"VLINK_MQTT_DOMAIN", "", "Domain id appended as MQTT topic suffix (_<domain>) for tenant isolation.", false},
      {"VLINK_MQTT_QOS", "", "MQTT default QoS level for publish/subscribe (0 / 1 / 2, default 1).", false},
      {"VLINK_MQTT_CLEAN_SESSION", "", "MQTT clean session flag (true / false, default true).", false},
      {"VLINK_MQTT_KEEPALIVE", "", "MQTT keepalive interval in seconds (0-65535, default 60).", false},
      {"VLINK_MQTT_CONNECT_TIMEOUT", "", "MQTT connect timeout in seconds (default 5).", false},
      {"VLINK_MQTT_AUTO_RECONNECT", "", "Enable MQTT automatic reconnect on disconnect (default true).", false},
      {"VLINK_MQTT_RECONNECT_INTERVAL_MS", "", "MQTT initial reconnect backoff interval in ms (default 1000).", false},
      {"VLINK_MQTT_RECONNECT_MAX_INTERVAL_MS", "", "MQTT maximum reconnect backoff interval in ms (default 30000).",
       false},
      {"VLINK_MQTT_RECONNECT_MAX_RETRIES", "", "MQTT max consecutive reconnect retries (0 = unlimited).", false},
#endif

#if defined(VLINK_SUPPORT_SOMEIP) || defined(VLINK_SUPPORT_VSOMEIP)
      {"VLINK_SOMEIP_BIND", "", "Backend for someip:// URLs (someip/osomeip or vsomeip).", false},
      {"VLINK_SOMEIP_REMAP", "", "Path to the SOME/IP topic mapping JSON file (overrides cfg mappings).", false},
#endif

#ifdef VLINK_SUPPORT_SOMEIP
      {"VLINK_SOMEIP_CFG", "", "Path to the OpenSOMEIP JSON configuration file (supports mappings).", false},
      {"VLINK_SOMEIP_TRANSPORT", "", "OpenSOMEIP L4 transport protocol (udp / tcp).", false},
      {"VLINK_SOMEIP_LOCAL_IP", "", "OpenSOMEIP local IPv4 bind address.", false},
      {"VLINK_SOMEIP_LOCAL_PORT", "", "OpenSOMEIP local port override.", false},
      {"VLINK_SOMEIP_REMOTE_IP", "", "OpenSOMEIP remote peer IPv4 address.", false},
      {"VLINK_SOMEIP_REMOTE_PORT", "", "OpenSOMEIP remote peer port override.", false},
      {"VLINK_SOMEIP_CLIENT_ID", "", "OpenSOMEIP client ID override.", false},
      {"VLINK_SOMEIP_INTERFACE_VERSION", "", "OpenSOMEIP interface major version.", false},
      {"VLINK_SOMEIP_SD", "", "Enable OpenSOMEIP Service Discovery (true / false).", false},
      {"VLINK_SOMEIP_SD_MULTICAST_IP", "", "OpenSOMEIP SD IPv4 multicast group address.", false},
      {"VLINK_SOMEIP_SD_MULTICAST_PORT", "", "OpenSOMEIP SD UDP port (default 30490).", false},
      {"VLINK_SOMEIP_E2E", "", "Enable OpenSOMEIP E2E protection (true / false).", false},
      {"VLINK_SOMEIP_E2E_DATA_ID", "", "OpenSOMEIP E2E Data ID (0-65535, defaults to Service ID).", false},
      {"VLINK_SOMEIP_E2E_CRC", "", "Enable OpenSOMEIP E2E CRC check (true / false, default true).", false},
      {"VLINK_SOMEIP_E2E_CRC_TYPE", "", "OpenSOMEIP Basic E2E CRC width (0/crc8, 1/crc16, 2/crc32).", false},
      {"VLINK_SOMEIP_E2E_OFFSET_BITS", "",
       "OpenSOMEIP E2E header offset in bits (default build 64-576, multiple of 8).", false},
#endif

#ifdef VLINK_SUPPORT_VSOMEIP
      {"VLINK_VSOMEIP_CFG", "", "Path to the vsomeip JSON configuration file or directory.", false},
#endif

      {"VLINK_SSL_VERIFY", "", "Enable TLS certificate verification.", false},
      {"VLINK_SSL_CA", "", "Path to the TLS CA bundle.", false},
      {"VLINK_SSL_CERT", "", "Path to the TLS client certificate.", false},
      {"VLINK_SSL_KEY", "", "Path to the TLS private key.", false},
      {"VLINK_SSL_KEY_PASS", "", "Password used to decrypt the TLS private key.", false},
      {"VLINK_SSL_CIPHERS", "", "Allowed TLS cipher list.", false},
      {"VLINK_SSL_SNI", "", "Server Name Indication override for TLS.", false},

#ifdef VLINK_ENABLE_LAUNCHER
      {"VLINK_LAUNCHER_PLUGIN_DIR", "", "Extra module plugin search directories for VLink Launcher.", false},
      {"VLINK_LAUNCHER_HOST_BIN", "", "Override path to the vlink-launcher host binary.", false},
      {"VLINK_LAUNCHER_CGROUP_ROOT", "", "Delegated Linux cgroup v2 root directory for process limits.", false},
      {"VLINK_LAUNCHER_MODE", "", "Default Launcher scheduler mode (single / multi / deterministic).", false},
      {"VLINK_LAUNCHER_QUEUE", "", "Default Launcher scheduler queue (normal / fifo / lockfree / priority).", false},
      {"VLINK_LAUNCHER_START_TIMEOUT_MS", "", "Default Launcher startup handshake timeout in ms.", false},
      {"VLINK_LAUNCHER_STOP_TIMEOUT_MS", "", "Default Launcher graceful stop timeout in ms.", false},
      {"VLINK_LAUNCHER_URL_PREFIX", "",
       "Internal Launcher VLink URL prefix (default dds:// or compiled fallback; supports shm://, shm2://, zenoh://).",
       false},
      {"VLINK_LAUNCHER_ANNOUNCE_URL", "", "Optional full VLink URL override for Launcher announce channel.", false},
      {"VLINK_LAUNCHER_STATUS_URL", "", "Optional full VLink URL override for Launcher status RPC channel.", false},
      {"VLINK_LAUNCHER_CONTROL_URL", "", "Optional full VLink URL override for Launcher control RPC channel.", false},
      {"VLINK_LAUNCHER_NOTIFY_URL", "", "Optional full VLink URL override for Launcher host/watchdog notify RPC.",
       false},
      {"VLINK_LAUNCHER_LOG_URL", "", "Target VLink URL for the vlink-launcher_log forwarding plugin.", false},
      {"VLINK_LAUNCHER_DOMAIN", "", "Internal Launcher VLink transport domain ID (0..255, default 0).", false},
      {"VLINK_LAUNCHER_NATIVE", "", "Bind internal Launcher transport to loopback (1=local, 0=LAN, default 1).", false},
      {"VLINK_LAUNCHER_SECURITY", "",
       "Enable encryption for internal Launcher VLink channels (1=on, 0=off, default 1 when ENABLE_SECURITY is built).",
       false},
      {"VLINK_LAUNCHER_KEY", "", "Security key for internal Launcher VLink channels (redacted in output).", false},
      {"VLINK_LAUNCHER_ALLOW_IP", "", "Explicit local bind address for internal Launcher DDS/Zenoh channels.", false},
      {"VLINK_LAUNCHER_PEER_IP", "", "Peer IP or comma-separated Zenoh endpoints for remote Launcher control.", false},
      {"VLINK_LAUNCHER_PROXY", "", "Enable embedded ProxyServer inside Launcher (1=on, 0=off, default 1).", false},
      {"VLINK_LAUNCHER_USE_IOX", "", "Enable embedded Iceoryx RouDi inside Launcher ProxyServer (1=on, 0=off).", false},
#endif
  };

  int set_count = 0;
  int matched_count = 0;
  int shown_count = 0;

  for (auto& info : env_list) {
    if (!prefix.empty() && !vlink::Helpers::has_startwith(info.env_key, prefix)) {
      continue;
    }

    ++matched_count;
    std::string env_value = vlink::Utils::get_env(info.env_key);

    if (!env_value.empty()) {
      info.has_set = true;
      ++set_count;
    }

    info.env_value = std::move(env_value);

    if (info.has_set) {
      std::cout << kColorPass;
      std::cout << "[" << info.env_key << "]: ";
      const bool redact = (info.env_key == "VLINK_SSL_KEY_PASS" || info.env_key == "VLINK_MQTT_PASSWORD" ||
                           info.env_key == "VLINK_LAUNCHER_KEY");

      const bool is_url_env =
          (info.env_key == "VLINK_MQTT_BROKER" || info.env_key == "VLINK_LAUNCHER_URL_PREFIX" ||
           info.env_key == "VLINK_LAUNCHER_ANNOUNCE_URL" || info.env_key == "VLINK_LAUNCHER_STATUS_URL" ||
           info.env_key == "VLINK_LAUNCHER_CONTROL_URL" || info.env_key == "VLINK_LAUNCHER_NOTIFY_URL" ||
           info.env_key == "VLINK_LAUNCHER_LOG_URL");

      if (redact) {
        std::cout << "<redacted>";
      } else if (is_url_env) {
        const std::string_view uri(info.env_value);
        const size_t scheme_end = uri.find("://");
        const size_t authority_start = (scheme_end == std::string_view::npos) ? 0U : (scheme_end + 3U);
        const size_t path_start = uri.find('/', authority_start);
        const std::string_view authority_and_rest = (path_start == std::string_view::npos)
                                                        ? uri.substr(authority_start)
                                                        : uri.substr(authority_start, path_start - authority_start);
        const size_t at_pos = authority_and_rest.rfind('@');
        const size_t host_start =
            (at_pos == std::string_view::npos) ? authority_start : (authority_start + at_pos + 1U);
        const size_t query_pos = uri.find_first_of("?#", host_start);
        const std::string_view suffix = (query_pos == std::string_view::npos)
                                            ? uri.substr(host_start)
                                            : uri.substr(host_start, query_pos - host_start);

        std::cout << uri.substr(0, authority_start) << suffix;
      } else {
        std::cout << info.env_value.c_str();
      }

      std::cout << kColorReset << std::endl;

      std::cout << info.description << std::endl << std::endl;
      ++shown_count;
      continue;
    }

    if (available_case) {
      continue;
    }

    std::cout << kColorFail;
    std::cout << "[" << info.env_key << "]";
    std::cout << kColorReset << std::endl;

    std::cout << info.description << std::endl << std::endl;
    ++shown_count;
  }

  std::cout << kColorInfo << "Summary: " << set_count << "/" << matched_count << " VLink environment variables set";

  if (!prefix.empty()) {
    std::cout << " (shown " << shown_count << " matching prefix \"" << prefix << "\")";
  }

  std::cout << kColorReset << std::endl;

  return 0;
}
