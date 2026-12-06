# colours in a terminal that has them (e72shell sets TERM=xterm-256color)
case "$TERM" in
xterm*|*color*|screen*|tmux*)
	alias ls='ls --color=auto'
	alias grep='grep --color=auto'
	e=$(printf '\033')
	# green host, blue path; root: red #
	if [ "$(id -u)" = 0 ]; then c=31; else c=32; fi
	PS1="\[$e[1;32m\]\h\[$e[0m\]:\[$e[1;34m\]\w\[$e[0m\]\[$e[1;${c}m\]\\\$\[$e[0m\] "
	unset e c
	;;
esac
