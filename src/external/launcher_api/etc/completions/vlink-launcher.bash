# VLink bash completion for vlink-launcher.

_vlink_launcher() {
    local cur="${COMP_WORDS[COMP_CWORD]}"
    local prev="${COMP_WORDS[COMP_CWORD-1]}"
    local idx=1
    local cmd=""
    local cli_subcmds="validate inspect graph ps status top stop start-unit stop-unit restart-unit start-group stop-group restart-group wait-ready events list"
    local net_opts="-u --url-prefix --announce-url --status-url --control-url --notify-url -d --domain-id --remote --no-security -k --key --allow-ip --peer-ip"

    COMPREPLY=()

    if [[ "${COMP_WORDS[1]}" == "--server" || "${COMP_WORDS[1]}" == "--cli" ]]; then
        idx=2
    fi
    cmd="${COMP_WORDS[${idx}]}"

    if (( COMP_CWORD == 1 )); then
        if [[ "$cur" == -* ]]; then
            _vlink_bash_complete_words "--server --cli -h --help -v --version" "$cur"
            return
        fi
        _vlink_bash_complete_words "--server --cli run exec host ${cli_subcmds} -h --help -v --version" "$cur"
        local words=("${COMPREPLY[@]}")
        _vlink_bash_complete_files_ext "$cur" "toml"
        COMPREPLY=("${words[@]}" "${COMPREPLY[@]}")
        return
    fi

    if (( COMP_CWORD == 2 )) && [[ "${COMP_WORDS[1]}" == "--server" ]]; then
        if [[ "$cur" == -* ]]; then
            _vlink_bash_complete_words "-h --help" "$cur"
            return
        fi
        _vlink_bash_complete_words "run exec host -h --help" "$cur"
        local words=("${COMPREPLY[@]}")
        _vlink_bash_complete_files_ext "$cur" "toml"
        COMPREPLY=("${words[@]}" "${COMPREPLY[@]}")
        return
    fi

    if (( COMP_CWORD == 2 )) && [[ "${COMP_WORDS[1]}" == "--cli" ]]; then
        _vlink_bash_complete_words "${cli_subcmds} -h --help" "$cur"
        return
    fi

    case "$prev" in
        -u|--url-prefix)
            _vlink_bash_complete_words "dds:// ddsc:// ddsr:// zenoh:// shm:// shm2:// intra://" "$cur"
            return
            ;;
        --unit-mode)
            _vlink_bash_complete_words "plugin process" "$cur"
            return
            ;;
        --mode)
            _vlink_bash_complete_words "single multi deterministic" "$cur"
            return
            ;;
        --queue)
            _vlink_bash_complete_words "normal lockfree priority" "$cur"
            return
            ;;
        --os-policy)
            _vlink_bash_complete_words "default fifo rr" "$cur"
            return
            ;;
        --plugin-dir)
            COMPREPLY=()
            while IFS= read -r _dir; do
                COMPREPLY+=("$_dir")
            done < <(compgen -d -- "$cur")
            return
            ;;
        --only|--skip|--group|--unit|--env|--class|--name|--params|--remaps|--period-ms|--threads|--priority|--os-priority|--cpu-mask|--tick-ms|--stop-timeout-ms|--interval-ms|--timeout-ms|--last|-d|--domain-id|-k|--key|--allow-ip|--peer-ip|--announce-url|--status-url|--control-url|--notify-url)
            return
            ;;
    esac

    case "$cmd" in
        run|*.toml)
            if [[ "$cur" == -* ]]; then
                _vlink_bash_complete_words "--only --skip --group --unit-mode --env --dry-run --json --plain --no-state --no-proxy --use-iox ${net_opts} -h --help" "$cur"
                return
            fi
            _vlink_bash_complete_files_ext "$cur" "toml"
            ;;
        validate)
            if [[ "$cur" == -* ]]; then
                _vlink_bash_complete_words "--only --skip --group --unit-mode --deployment --json --plain -h --help" "$cur"
                return
            fi
            _vlink_bash_complete_files_ext "$cur" "toml"
            ;;
        inspect)
            if [[ "$cur" == -* ]]; then
                _vlink_bash_complete_words "--only --skip --group --unit-mode --json --plain -h --help" "$cur"
                return
            fi
            _vlink_bash_complete_files_ext "$cur" "toml"
            ;;
        graph)
            if [[ "$cur" == -* ]]; then
                _vlink_bash_complete_words "--only --skip --group --unit-mode -h --help" "$cur"
                return
            fi
            _vlink_bash_complete_files_ext "$cur" "toml"
            ;;
        ps)
            _vlink_bash_complete_words "--json --plain ${net_opts} -h --help" "$cur"
            ;;
        status)
            _vlink_bash_complete_words "--unit --watch --interval-ms --json --plain ${net_opts} -h --help" "$cur"
            ;;
        top)
            _vlink_bash_complete_words "--unit --interval-ms --plain ${net_opts} -h --help" "$cur"
            ;;
        stop)
            _vlink_bash_complete_words "--timeout-ms --json --plain ${net_opts} -h --help" "$cur"
            ;;
        start-unit|stop-unit|restart-unit|start-group|stop-group|restart-group)
            _vlink_bash_complete_words "--timeout-ms --json --plain ${net_opts} -h --help" "$cur"
            ;;
        wait-ready)
            _vlink_bash_complete_words "--unit --timeout-ms --json --plain ${net_opts} -h --help" "$cur"
            ;;
        events)
            _vlink_bash_complete_words "--unit --last --json --plain ${net_opts} -h --help" "$cur"
            ;;
        list)
            _vlink_bash_complete_words "--plugin-dir --json -h --help" "$cur"
            ;;
        exec)
            _vlink_bash_complete_words "--class --name --plugin-dir --params --remaps --period-ms --mode --threads --queue --priority --os-policy --os-priority --cpu-mask --tick-ms --stop-timeout-ms --no-state --no-proxy --use-iox --plain ${net_opts} -h --help" "$cur"
            ;;
        host)
            _vlink_bash_complete_words "-h --help" "$cur"
            ;;
    esac
}

_vlink_bash_register_completion _vlink_launcher vlink-launcher launcher
