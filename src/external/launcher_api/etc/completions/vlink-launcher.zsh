#compdef vlink-launcher launcher

_vlink-launcher() {
  local -a subcommands
  subcommands=(
    '--server:Explicitly select launcher server mode (run|exec|host)'
    '--cli:Explicitly select launcher CLI mode'
    'run:[server] Run a TOML launch manifest'
    'exec:[server] Run a single module plugin directly without a TOML manifest'
    'host:[server] Internal managed process host loader'
    'validate:[cli] Validate a TOML launch manifest'
    'inspect:[cli] Inspect resolved process hosts, groups, policy sources, and limits'
    'graph:[cli] Export dependency graph in DOT format'
    'ps:[cli] List running vlink-launcher instances'
    'status:[cli] Show live unit statuses, failures, and optional interactive TUI (--watch)'
    'top:[cli] Launch interactive keyboard TUI dashboard for a running instance'
    'stop:[cli] Gracefully stop a running instance'
    'start-unit:[cli] Start a stopped unit in a running instance'
    'stop-unit:[cli] Stop a unit (suppresses auto-restart until start-unit)'
    'restart-unit:[cli] Restart a single unit in place'
    'start-group:[cli] Start all units in a functional group'
    'stop-group:[cli] Stop all units in a functional group'
    'restart-group:[cli] Restart all units in a functional group'
    'wait-ready:[cli] Wait until an instance or single unit reports ready'
    'events:[cli] Show recent lifecycle events of a running instance'
    'list:[cli] List module classes in a plugin library'
  )

  local cmd_idx=2
  if [[ "${words[2]}" == "--server" || "${words[2]}" == "--cli" ]]; then
    cmd_idx=3
  fi

  if (( CURRENT == 2 )); then
    _describe 'command' subcommands
    _files -g '*.toml'
    return
  fi

  if (( CURRENT == cmd_idx )); then
    if [[ "${words[2]}" == "--server" ]]; then
      local -a srv_cmds=(
        'run:Run a TOML launch manifest'
        'exec:Run a single plugin module'
        'host:Internal managed process host loader'
      )
      _describe 'server command' srv_cmds
      _files -g '*.toml'
      return
    elif [[ "${words[2]}" == "--cli" ]]; then
      local -a cli_cmds=(
        'validate:Validate a TOML launch manifest'
        'inspect:Inspect resolved process hosts, groups, policy sources, and limits'
        'graph:Export dependency graph in DOT format'
        'ps:List running vlink-launcher instances'
        'status:Show live unit statuses and optional interactive TUI'
        'top:Launch interactive keyboard TUI dashboard'
        'stop:Gracefully stop a running instance'
        'start-unit:Start a stopped unit'
        'stop-unit:Stop a unit'
        'restart-unit:Restart a single unit'
        'start-group:Start all units in a group'
        'stop-group:Stop all units in a group'
        'restart-group:Restart all units in a group'
        'wait-ready:Wait until an instance or unit reports ready'
        'events:Show recent lifecycle events'
        'list:List module classes in a plugin library'
      )
      _describe 'cli command' cli_cmds
      return
    fi
  fi

  local -a net_args=(
    '(-u --url-prefix)'{-u,--url-prefix}'[Internal VLink URL prefix]:prefix:(dds:// ddsc:// ddsr:// zenoh:// shm:// shm2:// intra://)'
    '--announce-url=[Optional full URL override for announce channel]:url:'
    '--status-url=[Optional full URL override for status RPC]:url:'
    '--control-url=[Optional full URL override for control RPC]:url:'
    '--notify-url=[Optional full URL override for notify RPC]:url:'
    '(-d --domain-id)'{-d,--domain-id=}'[Internal VLink domain ID (0..255)]:domain:'
    '--remote[Allow LAN/remote Launcher control (native_mode=false)]'
    '--no-security[Disable VLink channel encryption on internal Launcher channels]'
    '(-k --key)'{-k,--key=}'[Security key for internal Launcher channels]:key:'
    '--allow-ip=[Local bind IPv4 for internal Launcher channels]:ip:'
    '--peer-ip=[Unicast peer IPv4 for remote Launcher control]:ip:'
  )

  case "${words[${cmd_idx}]}" in
    run|*.toml)
      _arguments \
        '--only=[Comma-separated unit names]:units:' \
        '--skip=[Comma-separated unit names]:units:' \
        '--group=[Comma-separated group names]:groups:' \
        '--unit-mode=[Override module deployment mode]:mode:(plugin process)' \
        '*--env=[Environment override KEY=VALUE]:env:' \
        '--dry-run[Print startup order and exit]' \
        '--json[Output JSON (with --dry-run)]' \
        '--plain[Disable ANSI colors and box drawing]' \
        '--no-state[Disable VLink control/status RPC service]' \
        '--no-proxy[Disable embedded ProxyServer]' \
        '--use-iox[Enable embedded Iceoryx RouDi in ProxyServer]' \
        "${net_args[@]}" \
        '*:manifest:_files -g "*.toml"'
      ;;
    validate)
      _arguments \
        '--only=[Comma-separated unit names]:units:' \
        '--skip=[Comma-separated unit names]:units:' \
        '--group=[Comma-separated group names]:groups:' \
        '--unit-mode=[Override module deployment mode]:mode:(plugin process)' \
        '--deployment[Verify host binary, plugins, commands, and cwds on this host]' \
        '--json[Output JSON]' \
        '--plain[Disable ANSI colors and box drawing]' \
        '*:manifest:_files -g "*.toml"'
      ;;
    inspect)
      _arguments \
        '--only=[Comma-separated unit names]:units:' \
        '--skip=[Comma-separated unit names]:units:' \
        '--group=[Comma-separated group names]:groups:' \
        '--unit-mode=[Override module deployment mode]:mode:(plugin process)' \
        '--json[Output JSON]' \
        '--plain[Disable ANSI colors and box drawing]' \
        '*:manifest:_files -g "*.toml"'
      ;;
    graph)
      _arguments \
        '--only=[Comma-separated unit names]:units:' \
        '--skip=[Comma-separated unit names]:units:' \
        '--group=[Comma-separated group names]:groups:' \
        '--unit-mode=[Override module deployment mode]:mode:(plugin process)' \
        '*:manifest:_files -g "*.toml"'
      ;;
    ps)
      _arguments '--json[Output JSON]' '--plain[Disable ANSI colors]' "${net_args[@]}"
      ;;
    status)
      _arguments \
        '--unit=[Filter to a single unit]:unit:' \
        '--watch[Live refresh / interactive TUI on TTY]' \
        '--interval-ms=[Refresh interval in ms]:ms:' \
        '--json[Output JSON / NDJSON stream]' \
        '--plain[Disable ANSI colors and TUI]' \
        "${net_args[@]}" \
        '*:target:'
      ;;
    top)
      _arguments \
        '--unit=[Initial unit filter]:unit:' \
        '--interval-ms=[Refresh interval in ms]:ms:' \
        '--plain[Disable interactive TUI]' \
        "${net_args[@]}" \
        '*:target:'
      ;;
    stop)
      _arguments '--timeout-ms=[Graceful stop timeout in ms]:ms:' '--json[Output JSON]' '--plain[Disable ANSI colors]' "${net_args[@]}" '*:target:'
      ;;
    start-unit|stop-unit|restart-unit|start-group|stop-group|restart-group)
      _arguments \
        '--timeout-ms=[Control wait timeout in ms]:ms:' \
        '--json[Output JSON]' \
        '--plain[Disable ANSI colors]' \
        "${net_args[@]}" \
        '*:args:'
      ;;
    wait-ready)
      _arguments \
        '--unit=[Wait for a single unit]:unit:' \
        '--timeout-ms=[Readiness timeout in ms]:ms:' \
        '--json[Output JSON]' \
        '--plain[Disable ANSI colors]' \
        "${net_args[@]}" \
        '*:target:'
      ;;
    events)
      _arguments \
        '--unit=[Filter events by unit]:unit:' \
        '--last=[Number of recent events to show]:count:' \
        '--json[Output JSON]' \
        '--plain[Disable ANSI colors]' \
        "${net_args[@]}" \
        '*:target:'
      ;;
    list)
      _arguments '*--plugin-dir=[Plugin search directory]:dir:_files -/' '--json[Output JSON]' '*:lib:'
      ;;
    exec)
      _arguments \
        '--class=[Exported module class]:class:' \
        '--name=[Unit name]:name:' \
        '*--plugin-dir=[Plugin search directory]:dir:_files -/' \
        '--params=[JSON params]:json:' \
        '--remaps=[JSON remaps]:json:' \
        '--period-ms=[Tick period in ms]:ms:' \
        '--mode=[Scheduler mode]:mode:(single multi deterministic)' \
        '--threads=[Worker thread count for multi mode]:threads:' \
        '--queue=[Queue type]:queue:(normal lockfree priority)' \
        '--priority=[Task priority]:prio:' \
        '--os-policy=[OS policy]:policy:(default fifo rr)' \
        '--os-priority=[OS priority]:prio:' \
        '--cpu-mask=[CPU mask]:mask:' \
        '--tick-ms=[Deterministic auto-tick in ms]:ms:' \
        '--stop-timeout-ms=[Graceful stop timeout in ms]:ms:' \
        '--no-state[Disable VLink control/status RPC service]' \
        '--no-proxy[Disable embedded ProxyServer]' \
        '--use-iox[Enable embedded Iceoryx RouDi in ProxyServer]' \
        '--plain[Disable ANSI colors and startup banner]' \
        "${net_args[@]}" \
        '*:lib:'
      ;;
    host)
      _arguments '-h[Show help]' '--help[Show help]'
      ;;
  esac
}

if (( $+functions[_vlink_zsh_register_completion] )); then
  _vlink_zsh_register_completion _vlink-launcher vlink-launcher launcher
elif (( $+functions[compdef] )); then
  compdef _vlink-launcher vlink-launcher launcher
fi
