#compdef vlink-launcher launcher

_vlink-launcher_complete_url() {
  local cur="${words[CURRENT]}"

  [[ "$cur" == *://* ]] && return 0
  compadd "$@" -Q -S '' -- dds:// ddsc:// ddsr:// zenoh:// shm:// shm2:// intra://
}

_vlink-launcher_complete_plugin() {
  if (( $+functions[_vlink_zsh_complete_plugin_file] )); then
    _vlink_zsh_complete_plugin_file
  else
    _files -g "*.(so|dll|dylib)"
  fi
}

_vlink-launcher() {
  local curcontext="$curcontext" state state_descr line
  typeset -A opt_args
  local role="${words[2]}"

  local -a srv_cmds=(
    'run:[server] Run a TOML launch manifest'
    'exec:[server] Run a single module plugin directly without a TOML manifest'
    'host:[server] Internal managed process host loader'
  )
  local -a cli_cmds=(
    'validate:[cli] Validate a TOML launch manifest'
    'inspect:[cli] Inspect control and proxy settings, process hosts, groups, policies, and limits'
    'doctor:[cli] Check local capabilities, a deployment, or a running instance'
    'graph:[cli] Export startup or scheduler DAGs'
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
    'wait-ready:[cli] Wait until an instance, unit or group reports ready'
    'events:[cli] Show recent lifecycle events of a running instance'
    'list:[cli] List module classes in a plugin library'
  )
  local -a help_arg=(
    '(-h --help)'{-h,--help}'[Show help]'
  )
  local -a manifest_args=(
    '*--env=[Set environment variable KEY=VALUE]:env:'
    '*--overlay=[Apply a TOML overlay]:overlay:_files -g "*.toml"'
    '--only=[Comma-separated unit names]:units:'
    '--skip=[Comma-separated unit names]:units:'
    '--group=[Comma-separated group names]:groups:'
    '--unit-mode=[Override module deployment mode]:mode:(plugin process)'
  )
  local -a net_args=(
    '(-u --url-prefix)'{-u,--url-prefix=}'[Internal VLink URL prefix]:prefix:_vlink-launcher_complete_url'
    '--announce-url=[Optional full URL override for announce channel]:url:_vlink-launcher_complete_url'
    '--status-url=[Optional full URL override for status RPC]:url:_vlink-launcher_complete_url'
    '--control-url=[Optional full URL override for control RPC]:url:_vlink-launcher_complete_url'
    '--notify-url=[Optional full URL override for notify RPC]:url:_vlink-launcher_complete_url'
    '(-d --domain-id)'{-d,--domain-id=}'[Launcher control domain ID (0..255), independent of the proxy domain]:domain:'
    '--remote[Allow LAN/remote Launcher control (native_mode=false)]'
    '--no-security[Disable VLink channel encryption on internal Launcher channels]'
    '(-k --key)'{-k,--key=}'[Security key for internal Launcher channels]:key:'
    '--allow-ip=[Local bind IP for internal Launcher channels]:ip:'
    '--peer-ip=[Peer IP or comma-separated Zenoh endpoints]:peer:'
  )

  _arguments -C \
    '(--server --cli)--server[Explicitly select launcher server mode (run|exec|host)]' \
    '(--server --cli)--cli[Explicitly select launcher CLI mode]' \
    '(-h --help)'{-h,--help}'[Show help]' \
    '(-v --version)'{-v,--version}'[Show version]' \
    '(-)1: :->cmd' \
    '(-)*:: :->args'

  case "$state" in
    cmd)
      if [[ "$role" == --server ]]; then
        _describe -t commands 'server command' srv_cmds
        _files -g '*.toml'
      elif [[ "$role" == --cli ]]; then
        _describe -t commands 'cli command' cli_cmds
      else
        local -a all_cmds=("${srv_cmds[@]}" "${cli_cmds[@]}")
        _describe -t commands 'vlink-launcher command' all_cmds
        _files -g '*.toml'
      fi
      ;;
    args)
      case "$line[1]" in
        run|*.toml)
          local -a manifest_arg=()
          [[ "$line[1]" == run ]] && manifest_arg=('1:manifest:_files -g "*.toml"')
          _arguments \
            "${manifest_args[@]}" \
            '--dry-run[Print startup order and exit]' \
            '--json[Output JSON (with --dry-run)]' \
            '--plain[Disable ANSI colors and box drawing]' \
            '--no-state[Disable VLink control/status RPC service]' \
            '--no-proxy[Disable embedded ProxyServer]' \
            '--use-iox[Enable embedded Iceoryx RouDi in ProxyServer]' \
            "${net_args[@]}" \
            "${help_arg[@]}" \
            "${manifest_arg[@]}"
          ;;
        validate)
          _arguments \
            "${manifest_args[@]}" \
            '--deployment[Verify host binary, plugins, commands, and cwds on this host]' \
            '--json[Output JSON]' \
            '--plain[Disable ANSI colors and box drawing]' \
            "${help_arg[@]}" \
            '1:manifest:_files -g "*.toml"'
          ;;
        inspect)
          _arguments \
            "${manifest_args[@]}" \
            '--explain[Explain unit selection and exclusions]' \
            '--json[Output JSON]' \
            '--plain[Output plain text]' \
            "${help_arg[@]}" \
            '1:manifest:_files -g "*.toml"'
          ;;
        doctor)
          _arguments \
            '(1 --env --overlay --only --skip --group --unit-mode --no-proxy --use-iox)--instance=[Check a running launcher]:name or PID:' \
            '(1)--timeout-ms=[Instance query timeout in ms]:ms:' \
            '(--use-iox --instance)--no-proxy[Check without embedded ProxyServer]' \
            '(--no-proxy --instance)--use-iox[Check with embedded Iceoryx RouDi]' \
            "${(@)manifest_args/#/(--instance --timeout-ms)}" \
            '--json[Output diagnostic checks as JSON]' \
            '--plain[Disable ANSI colors and box drawing]' \
            "${net_args[@]}" \
            "${help_arg[@]}" \
            '(--instance --timeout-ms)1::manifest:_files -g "*.toml"'
          ;;
        graph)
          _arguments \
            "${manifest_args[@]}" \
            '--schedulers[Show task dependencies within each scheduler]' \
            '(--json --dot)--text[Show nodes and predecessors as plain text]' \
            '(--text --json)--dot[Export a Graphviz DOT graph]' \
            '(--text --dot)--json[Output graph nodes and dependencies as JSON]' \
            "${help_arg[@]}" \
            '1:manifest:_files -g "*.toml"'
          ;;
        ps)
          _arguments \
            '--timeout-ms=[Instance discovery window in ms]:ms:' \
            '--json[Output JSON]' '--plain[Disable ANSI colors]' "${net_args[@]}" "${help_arg[@]}"
          ;;
        status)
          _arguments \
            '(--group --failed --summary)--unit=[Filter to a single unit]:unit:' \
            '(--unit --schedulers --processes --perf)--group=[Filter to a group]:group:' \
            '(--unit --schedulers --processes --perf)--failed[Show failed units]' \
            '(--unit --schedulers --processes --perf)--summary[Show a compact summary]' \
            '(--group --failed --summary --processes)--schedulers[Show scheduler, routine and component diagnostics]' \
            '(--group --failed --summary --schedulers --perf)--processes[Show process resource usage]' \
            '(--group --failed --summary --processes)--perf[Show DAG performance statistics]' \
            '--watch[Live refresh / interactive TUI on TTY]' \
            '--interval-ms=[Refresh interval in ms]:ms:' \
            '--json[Output JSON / NDJSON stream]' \
            '--plain[Disable ANSI colors and TUI]' \
            "${net_args[@]}" \
            "${help_arg[@]}" \
            '1:target:'
          ;;
        top)
          _arguments \
            '--unit=[Initial unit filter]:unit:' \
            '(--processes)--schedulers[Open the scheduler view with routine and component diagnostics]' \
            '(--schedulers --perf)--processes[Open the process view]' \
            '(--processes)--perf[Show DAG performance statistics]' \
            '--interval-ms=[Refresh interval in ms]:ms:' \
            '--plain[Disable interactive TUI]' \
            "${net_args[@]}" \
            "${help_arg[@]}" \
            '1:target:'
          ;;
        stop)
          _arguments \
            '--timeout-ms=[Graceful stop timeout in ms]:ms:' \
            '--json[Output JSON]' \
            '--plain[Disable ANSI colors]' \
            "${net_args[@]}" \
            "${help_arg[@]}" \
            '1:target:'
          ;;
        start-unit | stop-unit | restart-unit)
          _arguments \
            '--dry-run[Preview the operation without changing the instance]' \
            '--timeout-ms=[Control wait timeout in ms]:ms:' \
            '--json[Output JSON]' \
            '--plain[Disable ANSI colors]' \
            "${net_args[@]}" \
            "${help_arg[@]}" \
            '1:target:' \
            '2:unit:'
          ;;
        start-group | stop-group | restart-group)
          _arguments \
            '--dry-run[Preview the operation without changing the instance]' \
            '--timeout-ms=[Control wait timeout in ms]:ms:' \
            '--json[Output JSON]' \
            '--plain[Disable ANSI colors]' \
            "${net_args[@]}" \
            "${help_arg[@]}" \
            '1:target:' \
            '2:group:'
          ;;
        wait-ready)
          _arguments \
            '(--group)--unit=[Wait for a single unit]:unit:' \
            '(--unit)--group=[Wait for a group]:group:' \
            '--stable-ms=[Required continuous readiness in ms]:ms:' \
            '--timeout-ms=[Readiness timeout in ms]:ms:' \
            '--json[Output JSON]' \
            '--plain[Disable ANSI colors]' \
            "${net_args[@]}" \
            "${help_arg[@]}" \
            '1:target:'
          ;;
        events)
          _arguments \
            '--unit=[Filter events by unit]:unit:' \
            '--group=[Filter events by group]:group:' \
            '--last=[Number of recent events to show]:count:' \
            '--since-seq=[Only events after this sequence number]:sequence:' \
            '--follow[Follow new lifecycle events]' \
            '--interval-ms=[Polling interval in ms]:ms:' \
            '--json[Output JSON]' \
            '--plain[Disable ANSI colors]' \
            "${net_args[@]}" \
            "${help_arg[@]}" \
            '1:target:'
          ;;
        list)
          _arguments \
            '*--plugin-dir=[Plugin search directory]:dir:_files -/' \
            '--json[Output JSON]' \
            "${help_arg[@]}" \
            '1:lib:_vlink-launcher_complete_plugin'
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
            '--queue=[Queue type]:queue:(normal fifo lockfree priority)' \
            '--priority=[Task and routine priority]:prio:' \
            '--os-policy=[OS policy]:policy:(default fifo rr)' \
            '--os-priority=[OS priority]:prio:' \
            '--cpus=[Comma-separated CPU IDs]:cpus:' \
            '--pin-workers[Pin one multi-mode worker per CPU in --cpus order]' \
            '--tick-ms=[Deterministic auto-tick in ms]:ms:' \
            '--stop-timeout-ms=[Graceful stop timeout in ms]:ms:' \
            '--no-state[Disable VLink control/status RPC service]' \
            '--no-proxy[Disable embedded ProxyServer]' \
            '--use-iox[Enable embedded Iceoryx RouDi in ProxyServer]' \
            '--plain[Disable ANSI colors and box drawing]' \
            "${net_args[@]}" \
            "${help_arg[@]}" \
            '1:lib:_vlink-launcher_complete_plugin'
          ;;
        host)
          _arguments "${help_arg[@]}"
          ;;
      esac
      ;;
  esac
}

if (( $+functions[_vlink_zsh_register_completion] )); then
  _vlink_zsh_register_completion _vlink-launcher vlink-launcher launcher
elif (( $+functions[compdef] )); then
  compdef _vlink-launcher vlink-launcher launcher
fi
