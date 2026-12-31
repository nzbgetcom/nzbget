/*!
 * This file is part of nzbget. See <https://nzbget.com>.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/*
 * Page "New options" in the settings: which options came with which version, which got another default value and which
 * are gone. Made for updates, when the own configuration file is older than the program.
 *
 * To add an option: put its name into "added" of its version. "Server1.", "Feed1." and so on stand for all sets of the
 * section. The default value and the description are read from the template, so they are not repeated here.
 */

/*** NEW OPTIONS ********************************************************/

var NewOptions = (new function($)
{
	'use strict';

	// Newest first. "changed" is [option, old default, new default]. "behavior" is for options that kept their name and
	// default value but work differently; what is different is in the text "newopt_behavior_<option>".
	var VERSIONS = [
		{
			version: '27.0',
			added: ['PostDownloadRename', 'Server1.Mode', 'Server1.Quota', 'NetworkThreads', 'DiskThreads'],
			changed: [
				['Server1.Connections', '8', '16'],
				['FormAuth', 'no', 'yes'],
				['RenameIgnoreExt', '.zip, .7z, .rar, .par2', '']
			],
			behavior: ['RestrictedUsername'],
			removed: ['ArticleReadChunkSize']
		},
		{ version: '26.3', added: ['Feed1.CertVerification'], changed: [['WriteLog', 'append', 'rotate']] },
		{ version: '26.1', added: ['NzbDirArchiveScan', 'NzbDirArchiveAction'] },
		{ version: '26.0', added: ['SystemHealthCheck', 'HardLinking', 'HardLinkingIgnoreExt'] },
		{ version: '25.3', added: ['UseTempUnpackDir', 'Feed1.CategorySource'] },
		{ version: '24.6', added: ['RenameAfterUnpack', 'RenameIgnoreExt'] },
		{ version: '24.0', changed: [['Server1.Encryption', 'no', 'yes'], ['Server1.Port', '119', '563']] },
		{ version: '23.0', added: ['Server1.CertVerification'], changed: [['Server1.Connections', '4', '8']] }
	];

	function same(value1, value2)
	{
		return value1.trim().toLowerCase() === value2.trim().toLowerCase();
	}

	function valueText(value)
	{
		return value === '' ? I18n.translate('newopt_empty') : value;
	}

	// The option and, for a name like "Server1.Mode", the same option of the other sets. With "templates" instead the
	// entry from which new sets are made; it has a default value and a description, but no field on the page.
	function findOptions(config, name, templates)
	{
		var pattern = new RegExp('^' + name.replace('.', '\\.').replace('1\\.', '\\d+\\.') + '$', 'i');
		var options = [];
		config.forEach(function(conf)
		{
			conf.sections.forEach(function(section)
			{
				section.options.forEach(function(option)
				{
					if (pattern.test(option.name) && !!option.template === templates)
					{
						options.push(option);
					}
				});
			});
		});
		return options;
	}

	// First line of the description, without the marks for links to other options
	function summary(option)
	{
		var text = option.descriptionKey ? I18n.defaultValue(option.descriptionKey, option.description) : option.description;
		return (text || '').split('\n')[0].replace(/<([A-Za-z0-9.]+)>/g, '$1');
	}

	function addRow($body, config, name, kind, oldDefault, newDefault)
	{
		var options = findOptions(config, name, false);
		var info = options[0] || findOptions(config, name, true)[0];
		var $row = $('<tr>');
		var $name = $('<td>').appendTo($row);
		var $change = $('<td>').appendTo($row);
		var $value = $('<td>').appendTo($row);
		$body.append($row);

		if (options.length === 0)
		{
			// removed, or there is no set, for example no feed
			$name.text(name.replace('1.', '.'));
		}
		else
		{
			$('<a href="#">').text(options.length > 1 ? name.replace('1.', '.') : options[0].name)
				.attr('data-optid', options[0].formId)
				.on('click', function(e) { Config.scrollToOption(e, this); })
				.appendTo($name);
		}
		if (info)
		{
			$('<div class="newopt__summary">').text(summary(info)).appendTo($name);
		}

		if (kind === 'removed')
		{
			$change.text(I18n.translate('newopt_removed'));
			return;
		}

		if (kind === 'behavior')
		{
			$change.text(I18n.translate('newopt_behavior', I18n.translate('newopt_behavior_' + name.toLowerCase())));
		}
		else
		{
			$change.text(kind === 'added' ?
				I18n.translate('newopt_added', info ? valueText(info.defvalue) : '-') :
				I18n.translate('newopt_changed', valueText(oldDefault), valueText(newDefault)));
		}

		// one line per different value
		var seen = {};
		options.forEach(function(option)
		{
			var missing = option.value === null;
			var text = missing ? I18n.translate('newopt_not_set') : valueText(option.value);
			var old = kind === 'changed' && !missing && same(option.value, oldDefault) && !same(option.defvalue, oldDefault);
			if (seen[text])
			{
				return;
			}
			seen[text] = true;
			var $line = $('<div>').text(text).appendTo($value);
			if (missing)
			{
				$line.addClass('newopt__summary');
			}
			if (old)
			{
				$('<div class="txt-warning">').text(I18n.translate('newopt_still_old')).appendTo($value);
			}
		});
	}

	this.show = function($container, config)
	{
		$container.empty();
		$('<p>').text(I18n.translate('newopt_info')).appendTo($container);

		VERSIONS.forEach(function(entry)
		{
			$('<h4>').text(I18n.translate('newopt_version', entry.version)).appendTo($container);
			var $table = $('<table class="table table-condensed table-bordered newopt__table">').appendTo($container);
			$table.append($('<thead>').append($('<tr>').append(
				$('<th>').text(I18n.translate('newopt_option')),
				$('<th>').text(I18n.translate('newopt_change')),
				$('<th>').text(I18n.translate('newopt_your_value')))));
			var $body = $('<tbody>').appendTo($table);

			(entry.added || []).forEach(function(name) { addRow($body, config, name, 'added'); });
			(entry.changed || []).forEach(function(change) { addRow($body, config, change[0], 'changed', change[1], change[2]); });
			(entry.behavior || []).forEach(function(name) { addRow($body, config, name, 'behavior'); });
			(entry.removed || []).forEach(function(name) { addRow($body, config, name, 'removed'); });
		});
	}
}(jQuery));
