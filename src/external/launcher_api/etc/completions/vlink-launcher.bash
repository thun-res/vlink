# VLink bash completion for vlink-launcher.

_vlink_launcher_is_url_opt() {
    case "$1" in
        -u | --url-prefix | --announce-url | --status-url | --control-url | --notify-url)
            return 0
            ;;
    esac
    return 1
}

_vlink_launcher_is_value_opt() {
    case "$1" in
        -u | --url-prefix | --announce-url | --status-url | --control-url | --notify-url | \
        -d | --domain-id | -k | --key | --allow-ip | --peer-ip | --unit-mode | --mode | \
        --queue | --os-policy | --plugin-dir | --only | --skip | --group | --unit | --env | --overlay | \
        --class | --name | --params | --remaps | --period-ms | --threads | --priority | \
        --os-priority | --cpus | --tick-ms | --stop-timeout-ms | --interval-ms | \
        --timeout-ms | --last | --instance | --since-seq | --stable-ms)
            return 0
            ;;
    esac
    return 1
}

_vlink_launcher_complete_url() {
    local cur_word="$1"
    local prev_word="$2"

    if [[ "$cur_word" == *://* || "$prev_word" == ":" ]]; then
        return
    fi

    if [[ "$cur_word" == ":" ]]; then
        case "$prev_word" in
            dds | ddsc | ddsr | zenoh | shm | shm2 | intra)
                COMPREPLY=("//")
                compopt -o nospace 2>/dev/null || true
                ;;
        esac
        return
    fi

    _vlink_bash_complete_words "dds:// ddsc:// ddsr:// zenoh:// shm:// shm2:// intra://" "$cur_word"
    compopt -o nospace 2>/dev/null || true
}

_vlink_launcher_has_positional_after() {
    local start_idx="$1"
    local i word

    for ((i = start_idx; i < COMP_CWORD; i++)); do
        word="${COMP_WORDS[i]}"
        if _vlink_launcher_is_value_opt "$word"; then
            if (( i + 1 < COMP_CWORD )) && [[ "${COMP_WORDS[i+1]}" == "=" ]]; then
                ((i += 2))
            else
                ((i += 1))
            fi
            while (( i + 1 < COMP_CWORD )) && [[ "${COMP_WORDS[i+1]}" == ":" || "${COMP_WORDS[i+1]}" == "=" ]]; do
                ((i += 1))
                if (( i + 1 < COMP_CWORD )) && [[ "${COMP_WORDS[i+1]}" != -* && "${COMP_WORDS[i+1]}" != ":" && "${COMP_WORDS[i+1]}" != "=" ]]; then
                    ((i += 1))
                fi
            done
            continue
        fi
        if [[ "$word" == -* ]]; then
            continue
        fi
        return 0
    done

    return 1
}

_vlink_launcher() {
    local cur="${COMP_WORDS[COMP_CWORD]}"
    local prev="${COMP_WORDS[COMP_CWORD-1]}"
    local opt_word="$prev"
    local val_word="$cur"
    local idx=1
    local cmd=""
    local cli_subcmds="validate inspect doctor graph ps status top stop start-unit stop-unit restart-unit start-group stop-group restart-group wait-ready events list"
    local net_opts="-u --url-prefix --announce-url --status-url --control-url --notify-url -d --domain-id --remote --no-security -k --key --allow-ip --peer-ip"
    local manifest_opts="--only --skip --group --unit-mode --env --overlay"

    COMPREPLY=()

    if [[ "${COMP_WORDS[1]}" == "--server" || "${COMP_WORDS[1]}" == "--cli" ]]; then
        idx=2
    fi
    cmd="${COMP_WORDS[idx]:-}"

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
            _vlink_bash_complete_words "-h --help -v --version" "$cur"
            return
        fi
        _vlink_bash_complete_words "run exec host -h --help -v --version" "$cur"
        local words=("${COMPREPLY[@]}")
        _vlink_bash_complete_files_ext "$cur" "toml"
        COMPREPLY=("${words[@]}" "${COMPREPLY[@]}")
        return
    fi

    if (( COMP_CWORD == 2 )) && [[ "${COMP_WORDS[1]}" == "--cli" ]]; then
        _vlink_bash_complete_words "${cli_subcmds} -h --help -v --version" "$cur"
        return
    fi

    if [[ "$cur" == "=" ]] && _vlink_launcher_is_value_opt "$prev"; then
        opt_word="$prev"
        val_word=""
    elif [[ "$prev" == "=" ]] && (( COMP_CWORD >= 2 )) && _vlink_launcher_is_value_opt "${COMP_WORDS[COMP_CWORD-2]}"; then
        opt_word="${COMP_WORDS[COMP_CWORD-2]}"
        val_word="$cur"
    fi

    case "$opt_word" in
        -u | --url-prefix | --announce-url | --status-url | --control-url | --notify-url)
            _vlink_launcher_complete_url "$val_word" ""
            return
            ;;
        --unit-mode)
            _vlink_bash_complete_words "plugin process" "$val_word"
            return
            ;;
        --mode)
            _vlink_bash_complete_words "single multi deterministic" "$val_word"
            return
            ;;
        --queue)
            _vlink_bash_complete_words "normal fifo lockfree priority" "$val_word"
            return
            ;;
        --os-policy)
            _vlink_bash_complete_words "default fifo rr" "$val_word"
            return
            ;;
        --overlay)
            _vlink_bash_complete_files_ext "$val_word" "toml"
            return
            ;;
        --plugin-dir)
            _vlink_bash_complete_dirs "$val_word"
            return
            ;;
        --only | --skip | --group | --unit | --env | --class | --name | --params | --remaps | \
        --period-ms | --threads | --priority | --os-priority | --cpus | --tick-ms | \
        --stop-timeout-ms | --interval-ms | --timeout-ms | --last | -d | --domain-id | \
        --instance | --since-seq | --stable-ms | -k | --key | --allow-ip | --peer-ip)
            return
            ;;
    esac

    if [[ "$cur" == ":" ]] && (( COMP_CWORD >= 2 )); then
        if _vlink_launcher_is_url_opt "${COMP_WORDS[COMP_CWORD-2]}" || \
           ( (( COMP_CWORD >= 3 )) && [[ "${COMP_WORDS[COMP_CWORD-2]}" == "=" ]] && _vlink_launcher_is_url_opt "${COMP_WORDS[COMP_CWORD-3]}" ); then
            _vlink_launcher_complete_url "$cur" "$prev"
        fi
        return
    elif [[ "$prev" == ":" || "$prev" == "=" || "$cur" == "=" ]]; then
        return
    fi

    case "$cmd" in
        run | *.toml)
            if [[ "$cmd" == *.toml || "$cur" == -* ]] || _vlink_launcher_has_positional_after "$((idx + 1))"; then
                _vlink_bash_complete_words "${manifest_opts} --dry-run --json --plain --no-state --no-proxy --use-iox ${net_opts} -h --help" "$cur"
                return
            fi
            _vlink_bash_complete_files_ext "$cur" "toml"
            ;;
        validate)
            if [[ "$cur" == -* ]] || _vlink_launcher_has_positional_after "$((idx + 1))"; then
                _vlink_bash_complete_words "${manifest_opts} --deployment --json --plain -h --help" "$cur"
                return
            fi
            _vlink_bash_complete_files_ext "$cur" "toml"
            ;;
        inspect)
            if [[ "$cur" == -* ]] || _vlink_launcher_has_positional_after "$((idx + 1))"; then
                _vlink_bash_complete_words "${manifest_opts} --explain --json --plain -h --help" "$cur"
                return
            fi
            _vlink_bash_complete_files_ext "$cur" "toml"
            ;;
        doctor)
            local doctor_opts="--json --plain ${net_opts} -h --help"
            local instance_opt="--instance" proxy_opts="--no-proxy --use-iox" opt
            for opt in "${COMP_WORDS[@]:0:COMP_CWORD}"; do
                case "${opt%%=*}" in
                    --instance)
                        _vlink_bash_complete_words "--timeout-ms ${doctor_opts}" "$cur"
                        return
                        ;;
                    --no-proxy | --use-iox) instance_opt="" proxy_opts="" ;;
                    --env | --overlay | --only | --skip | --group | --unit-mode) instance_opt="" ;;
                esac
            done
            if _vlink_launcher_has_positional_after "$((idx + 1))"; then
                instance_opt=""
            elif [[ "$cur" != -* ]]; then
                _vlink_bash_complete_files_ext "$cur" "toml"
                return
            fi
            _vlink_bash_complete_words "${instance_opt} ${manifest_opts} ${proxy_opts} ${doctor_opts}" "$cur"
            ;;
        graph)
            if [[ "$cur" == -* ]] || _vlink_launcher_has_positional_after "$((idx + 1))"; then
                local formats="--text --dot --json"
                case " ${COMP_WORDS[*]:0:COMP_CWORD} " in
                    *" --text "* | *" --dot "* | *" --json "*) formats="" ;;
                esac
                _vlink_bash_complete_words "${manifest_opts} --schedulers ${formats} -h --help" "$cur"
                return
            fi
            _vlink_bash_complete_files_ext "$cur" "toml"
            ;;
        ps)
            _vlink_bash_complete_words "--timeout-ms --json --plain ${net_opts} -h --help" "$cur"
            ;;
        status | top)
            local unit_opt="--unit" filters="" processes="--processes" schedulers="--schedulers --perf" output="" opt
            if [[ "$cmd" == status ]]; then
                filters="--group --failed --summary"
                output="--watch --json"
            fi
            for opt in "${COMP_WORDS[@]:0:COMP_CWORD}"; do
                case "$opt" in
                    --unit | --unit=*) filters="" ;;
                    --group | --group=* | --failed | --summary) unit_opt="" processes="" schedulers="" ;;
                    --processes) filters="" schedulers="" ;;
                    --schedulers | --perf) filters="" processes="" ;;
                esac
            done
            _vlink_bash_complete_words "${unit_opt} ${filters} ${schedulers} ${processes} ${output} --interval-ms --plain ${net_opts} -h --help" "$cur"
            ;;
        stop)
            _vlink_bash_complete_words "--timeout-ms --json --plain ${net_opts} -h --help" "$cur"
            ;;
        start-unit | stop-unit | restart-unit | start-group | stop-group | restart-group)
            _vlink_bash_complete_words "--dry-run --timeout-ms --json --plain ${net_opts} -h --help" "$cur"
            ;;
        wait-ready)
            local target_opts="--unit --group"
            case " ${COMP_WORDS[*]:0:COMP_CWORD} " in
                *" --unit "* | *" --unit="* | *" --group "* | *" --group="*) target_opts="" ;;
            esac
            _vlink_bash_complete_words "${target_opts} --stable-ms --timeout-ms --json --plain ${net_opts} -h --help" "$cur"
            ;;
        events)
            _vlink_bash_complete_words "--unit --group --last --since-seq --follow --interval-ms --json --plain ${net_opts} -h --help" "$cur"
            ;;
        list)
            if [[ "$cur" == -* ]] || _vlink_launcher_has_positional_after "$((idx + 1))"; then
                _vlink_bash_complete_words "--plugin-dir --json -h --help" "$cur"
                return
            fi
            _vlink_bash_complete_files_ext "$cur" "${_vlink_bash_plugin_ext:-so|dll|dylib}"
            ;;
        exec)
            if [[ "$cur" == -* ]] || _vlink_launcher_has_positional_after "$((idx + 1))"; then
                _vlink_bash_complete_words "--class --name --plugin-dir --params --remaps --period-ms --mode --threads --queue --priority --os-policy --os-priority --cpus --pin-workers --tick-ms --stop-timeout-ms --no-state --no-proxy --use-iox --plain ${net_opts} -h --help" "$cur"
                return
            fi
            _vlink_bash_complete_files_ext "$cur" "${_vlink_bash_plugin_ext:-so|dll|dylib}"
            ;;
        host)
            _vlink_bash_complete_words "-h --help" "$cur"
            ;;
    esac
}

_vlink_bash_register_completion _vlink_launcher vlink-launcher launcher
