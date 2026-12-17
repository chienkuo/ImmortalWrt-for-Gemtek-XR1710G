for legacy_profile in /etc/profile.d/profile.legacy /etc/profile.d/profile.legacy.??????; do
	[ -f "$legacy_profile" ] || continue
	cat << END

 === NOTICE ========================================
 /etc/profile is no longer kept across upgrades.
 Your modified copy is no longer in use.
 Check /etc/profile.d/profile.legacy and any
 /etc/profile.d/profile.legacy.* backups.
 Move your changes to /etc/profile.d/*.sh and remove
 the backups to dismiss this message.
 ---------------------------------------------------

END
	break
done
unset legacy_profile
