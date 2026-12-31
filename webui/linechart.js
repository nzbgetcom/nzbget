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
 * In this module:
 *   LineChart.draw: a line with filled area, grid lines, one marked point and the point under the mouse, as SVG.
 *
 * Used for the speed and the data volumes in statistics.js and status.js. The colors are in style.css and the theme
 * files (classes "chart-..."), so the chart follows the selected theme without being drawn again.
 */

var LineChart = (new function()
{
	'use strict';

	var GRID_LINES = 4;     // above the zero line
	var MARGIN_TOP = 10;
	var MARGIN_RIGHT = 15;
	var MARGIN_BOTTOM = 20; // place for the labels below the chart
	var MARGIN_LEFT = 70;   // place for the values on the left

	// Adds an SVG element. Text goes through "textContent", so it is never read as HTML.
	function add(parent, name, attributes, text)
	{
		var element = document.createElementNS('http://www.w3.org/2000/svg', name);
		for (var key in attributes)
		{
			element.setAttribute(key, attributes[key]);
		}
		if (text !== undefined)
		{
			element.textContent = text;
		}
		parent.appendChild(element);
		return element;
	}

	// Distance between two grid lines: the first round number with which the highest value fits.
	function gridStep(highest)
	{
		var needed = (highest > 0 ? highest : 1) / GRID_LINES;
		var power = Math.pow(10, Math.floor(Math.log(needed) / Math.LN10));
		var round = [1, 1.5, 2, 2.5, 3, 4, 5, 6, 7.5, 10];
		for (var i = 0; i < round.length; i++)
		{
			// the small addition is for rounding errors, for example 0.3 / 0.1 = 2.9999999999999996
			if (round[i] * power * (1 + 1e-9) >= needed)
			{
				return round[i] * power;
			}
		}
		return 10 * power;
	}

	/*
	 * Draws the chart into $box and replaces the previous one there.
	 *   options.values:  numbers, null for "no value" (gap in the line)
	 *   options.units:   text behind the values on the left, for example " MB/s"
	 *   options.marked:  index of the marked point (the current time) or null
	 *   options.labels:  optional texts below the points, '' for none
	 *   options.onHover: called with the index of the point under the mouse
	 *   options.onLeave: called without a point under the mouse, also after drawing
	 */
	this.draw = function($box, options)
	{
		var values = options.values;
		var width = $box.width();
		var height = $box.height();
		var right = width - MARGIN_RIGHT;
		var bottom = height - MARGIN_BOTTOM;
		var step = gridStep(Math.max.apply(null, values.concat(0)));

		function x(index)
		{
			return values.length > 1 ? MARGIN_LEFT + (right - MARGIN_LEFT) * index / (values.length - 1) : (MARGIN_LEFT + right) / 2;
		}

		function y(value)
		{
			return bottom - (bottom - MARGIN_TOP) * value / (step * GRID_LINES);
		}

		$box.empty();
		var svg = add($box[0], 'svg', { width: width, height: height });

		// grid and the values on the left
		for (var line = 0; line <= GRID_LINES; line++)
		{
			var lineY = y(line * step);
			add(svg, 'line', { x1: MARGIN_LEFT, x2: right, y1: lineY, y2: lineY, 'class': 'chart-grid' });
			add(svg, 'text', { x: MARGIN_LEFT - 12, y: lineY + 4, 'text-anchor': 'end', 'class': 'chart-label' },
				parseFloat((line * step).toPrecision(6)) + options.units);
		}
		add(svg, 'line', { x1: MARGIN_LEFT, x2: MARGIN_LEFT, y1: MARGIN_TOP, y2: bottom, 'class': 'chart-grid' });
		add(svg, 'line', { x1: right, x2: right, y1: MARGIN_TOP, y2: bottom, 'class': 'chart-grid' });

		// areas and lines: a new part begins after each gap
		var part = [];
		for (var i = 0; i <= values.length; i++)
		{
			if (i < values.length && values[i] !== null)
			{
				part.push(x(i) + ',' + y(values[i]));
			}
			else if (part.length > 0)
			{
				var first = x(i - part.length);
				var last = x(i - 1);
				add(svg, 'polygon', { points: first + ',' + bottom + ' ' + part.join(' ') + ' ' + last + ',' + bottom, 'class': 'chart-area' });
				add(svg, 'polyline', { points: part.join(' '), 'class': 'chart-line' });
				part = [];
			}
		}

		// points and the texts below, the marked point is the last one and so above the others
		var dots = [];
		function addDot(index, name)
		{
			dots[index] = add(svg, 'circle', { cx: x(index), cy: y(values[index]), r: 3, 'class': name });
		}
		for (var p = 0; p < values.length; p++)
		{
			if (values[p] !== null && p !== options.marked)
			{
				addDot(p, 'chart-dot');
			}
			if (options.labels && options.labels[p])
			{
				add(svg, 'text', { x: x(p), y: height - 4, 'text-anchor': 'middle', 'class': 'chart-label' }, options.labels[p]);
			}
		}
		if (options.marked !== null && values[options.marked] !== null && values[options.marked] !== undefined)
		{
			addDot(options.marked, 'chart-dot chart-dot-marked');
		}

		// The point under the mouse is kept at $box, because the chart is drawn again with every refresh of the page.
		function hover(index)
		{
			var old = $box.data('chart-hover');
			if (old !== null && dots[old])
			{
				dots[old].setAttribute('r', 3);
			}
			if (index !== null && dots[index])
			{
				dots[index].setAttribute('r', 6);
			}
			$box.data('chart-hover', index);
			if (index !== null)
			{
				options.onHover(index);
			}
			else
			{
				options.onLeave();
			}
		}

		svg.addEventListener('mousemove', function(e)
		{
			var position = (e.clientX - svg.getBoundingClientRect().left - MARGIN_LEFT) / (right - MARGIN_LEFT);
			var index = Math.round(position * (values.length - 1));
			hover(Math.max(0, Math.min(values.length - 1, index)));
		});
		$box.off('mouseleave.chart').on('mouseleave.chart', function() { hover(null); });

		var previous = $box.data('chart-hover');
		hover(previous !== undefined && previous < values.length ? previous : null);
	};
});
