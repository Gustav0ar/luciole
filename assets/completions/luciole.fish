complete -c luciole -f
set -l first '__fish_use_subcommand; and not __fish_seen_argument -l new-window'
complete -c luciole -n "$first" -a '(__fish_complete_directories (commandline -ct))'
complete -c luciole -n "$first" -s h -l help -d 'Show help'
complete -c luciole -n "$first" -s v -l version -d 'Show version'
complete -c luciole -n "$first" -l new-window -d 'Open a fresh window'
complete -c luciole -n '__fish_seen_argument -l new-window; and __fish_use_subcommand' -F
complete -c luciole -n "$first" -a completions -d 'Print shell completions'
complete -c luciole -n '__fish_seen_subcommand_from completions' -a 'bash zsh fish'
complete -c luciole -n "$first" -a config -d 'Configuration commands'
complete -c luciole -n '__fish_seen_subcommand_from config; and not __fish_seen_subcommand_from validate' -a validate -d 'Validate a TOML file'
complete -c luciole -n '__fish_seen_subcommand_from config; and __fish_seen_subcommand_from validate' -F
