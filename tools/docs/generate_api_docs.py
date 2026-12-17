#!/usr/bin/env python3

# Generates the Markdown pages of the API reference.
# The script runs Doxygen with tools/docs/Doxyfile, then it converts the Doxygen XML to one
# Markdown page for each public header. MkDocs then makes the site from docs/ (see mkdocs.yml).
#
# Usage, from any directory: python3 tools/docs/generate_api_docs.py
# Doxygen 1.18 must be on the PATH.

import os
import re
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ET

ROOT_DIR = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
DOXYFILE = os.path.join('tools', 'docs', 'Doxyfile')
DOXYGEN_OUTPUT_DIR = os.path.join('build', 'docs', 'doxygen')
API_OUTPUT_DIR = os.path.join('docs', 'api')
NAMESPACE_PREFIX = 'joblet::'

def run_doxygen():
	os.makedirs(os.path.join(ROOT_DIR, DOXYGEN_OUTPUT_DIR), exist_ok=True)

	# Doxyfile sets WARN_AS_ERROR: a public symbol without a comment stops Doxygen with an error
	result = subprocess.run(['doxygen', DOXYFILE], cwd=ROOT_DIR, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
	for line in result.stdout.splitlines():
		if line.strip():
			print(line)

	if result.returncode != 0:
		print('Doxygen failed with exit code {}'.format(result.returncode))
		sys.exit(result.returncode)

def text_of(node):
	return '' if node is None else ''.join(node.itertext())

def escape_markdown(text):
	return text.replace('&', '&amp;').replace('<', '&lt;')

def slugify(text):
	# The same function as the toc extension of Python-Markdown
	text = re.sub(r'[^\w\s-]', '', text).strip().lower()
	return re.sub(r'[-\s]+', '-', text)

class DescriptionWriter:
	def __init__(self, links):
		self.links = links

	def write(self, node):
		return self.children(node).strip()

	def children(self, node):
		result = escape_markdown(node.text or '')
		for child in node:
			result += self.element(child)
			result += escape_markdown(child.tail or '')
		return result

	def element(self, node):
		tag = node.tag
		if tag == 'para':
			return '\n\n' + self.children(node).strip() + '\n\n'
		if tag == 'computeroutput':
			return '`' + text_of(node) + '`'
		if tag == 'emphasis':
			return '*' + self.children(node) + '*'
		if tag == 'bold':
			return '**' + self.children(node) + '**'
		if tag == 'ulink':
			return '[' + self.children(node) + '](' + node.get('url') + ')'
		if tag == 'ref':
			link = self.links.get(node.get('refid'))
			text = '`' + text_of(node) + '`'
			return '[' + text + '](' + link + ')' if link else text
		if tag == 'linebreak':
			return '<br>'
		if tag in ('itemizedlist', 'orderedlist'):
			marker = '-' if tag == 'itemizedlist' else '1.'
			items = [marker + ' ' + self.children(item).strip().replace('\n', '\n    ') for item in node.findall('listitem')]
			return '\n\n' + '\n'.join(items) + '\n\n'
		if tag in ('programlisting', 'verbatim'):
			if tag == 'verbatim':
				return '\n\n```cpp\n' + (node.text or '').strip('\n') + '\n```\n\n'
			lines = [self.code_line(line) for line in node.findall('codeline')]
			return '\n\n```cpp\n' + '\n'.join(lines) + '\n```\n\n'
		if tag == 'simplesect':
			title = {'return': 'Returns', 'note': 'Note', 'warning': 'Warning', 'see': 'See also'}.get(node.get('kind'), node.get('kind').capitalize())
			kind = 'warning' if node.get('kind') == 'warning' else 'note'
			return self.admonition(kind, title, self.children(node))
		if tag == 'xrefsect':
			title = node.findtext('xreftitle')
			kind = 'warning' if title == 'Deprecated' else 'note'
			return self.admonition(kind, title, self.children(node.find('xrefdescription')))
		if tag == 'parameterlist':
			items = []
			for item in node.findall('parameteritem'):
				names = ', '.join('`' + text_of(name) + '`' for name in item.iter('parametername'))
				items.append('- ' + names + ': ' + self.children(item.find('parameterdescription')).strip())
			return '\n\n**Parameters**\n\n' + '\n'.join(items) + '\n\n'
		return self.children(node)

	def code_line(self, node):
		text = ''
		for part in node.iter():
			if part.tag == 'sp':
				text += ' '
			elif part.text and part.tag != 'codeline':
				text += part.text
			if part.tag != 'codeline' and part.tail:
				text += part.tail
		return text

	def admonition(self, kind, title, body):
		body = re.sub(r'\n{3,}', '\n\n', body.strip())
		return '\n\n!!! {} "{}"\n\n'.format(kind, title) + '\n'.join('    ' + line if line else '' for line in body.split('\n')) + '\n\n'

def description_node_text(node):
	if node is None:
		return ''
	text = node.text or ''
	for child in node:
		if child.tag == 'para':
			text += (child.text or '') + ''.join(('' if part.tag == 'xrefsect' else text_of(part)) + (part.tail or '') for part in child)
		else:
			text += text_of(child)
		text += child.tail or ''
	return text

def has_description(node):
	return any(description_node_text(node.find(tag)).strip() for tag in ('briefdescription', 'detaileddescription'))

def page_name_of_header(header_file):
	return os.path.splitext(os.path.relpath(header_file, 'includes/joblet'))[0].replace('/', '_')

class MemberEntry:
	def __init__(self, kind, name, node, line):
		self.kind = kind
		self.name = name
		self.node = node
		self.line = line

class Entry:
	def __init__(self, kind, name, node, location, members=None):
		self.kind = kind
		self.name = name
		self.node = node
		self.file = location.get('file')
		self.line = int(location.get('line'))
		self.members = members or []

def collect_class_members(compound_node):
	members = []
	for section in compound_node.findall('sectiondef'):
		if not section.get('kind', '').startswith('public-'):
			continue
		for member in section.findall('memberdef'):
			if member.get('prot') != 'public':
				continue
			if not has_description(member):
				continue
			kind = member.get('kind')
			if kind not in ('function', 'typedef', 'enum', 'variable'):
				continue
			location = member.find('location')
			line = int(location.get('line')) if location is not None and location.get('line') else 0
			members.append(MemberEntry(kind, member.findtext('name'), member, line))
	members.sort(key=lambda m: m.line)
	return members

def collect_entries(xml_dir):
	index = ET.parse(os.path.join(xml_dir, 'index.xml')).getroot()

	entries = []
	file_descriptions = {}
	for compound in index.findall('compound'):
		kind = compound.get('kind')
		name = compound.findtext('name')
		if kind not in ('namespace', 'struct', 'class', 'file'):
			continue
		if kind != 'file' and not (name == 'joblet' or name.startswith(NAMESPACE_PREFIX)):
			continue
		if kind in ('struct', 'class') and 'joblet_impl::' in name:
			continue

		node = ET.parse(os.path.join(xml_dir, compound.get('refid') + '.xml')).getroot().find('compounddef')

		if kind == 'namespace':
			prefix = name[len(NAMESPACE_PREFIX):] + '::' if name != 'joblet' else ''
			for section in node.iter('sectiondef'):
				for member in section.findall('memberdef'):
					if member.get('kind') in ('function', 'typedef', 'enum', 'variable') and has_description(member):
						loc = member.find('location')
						if loc is not None and loc.get('file', '').startswith('includes/joblet/'):
							entries.append(Entry(member.get('kind'), prefix + member.findtext('name'), member, loc))
		elif kind in ('struct', 'class'):
			loc = node.find('location')
			if loc is None or not loc.get('file', '').startswith('includes/joblet/'):
				continue
			if has_description(node):
				members = collect_class_members(node)
				short_name = name[len(NAMESPACE_PREFIX):].replace(' ', '')
				entries.append(Entry(kind, short_name, node, loc, members))
		else:
			location = node.find('location')
			if location is None or not location.get('file', '').startswith('includes/joblet/'):
				continue
			if has_description(node):
				file_descriptions[location.get('file')] = node
			for section in node.iter('sectiondef'):
				for member in section.findall('memberdef'):
					if member.get('kind') == 'define' and has_description(member):
						loc = member.find('location')
						if loc is not None and loc.get('file', '').startswith('includes/joblet/'):
							entries.append(Entry('define', member.findtext('name'), member, loc))

	entries.sort(key=lambda entry: (entry.file, entry.line))
	return entries, file_descriptions

class SignatureWriter:
	def clean(self, text):
		text = re.sub(r'\s+', ' ', text).strip()
		# Doxygen writes 'const float *input' and 'joblet_t *', Joblet writes 'const float* input' and 'joblet_t*'
		text = re.sub(r'(\w) ([*&]+)(\w)', r'\1\2 \3', text)
		text = re.sub(r'(\w) ([*&]+)([,)])', r'\1\2\3', text)
		text = re.sub(r'(\w) ([*&]+)$', r'\1\2', text)
		text = re.sub(r'(?<!<)< ', '<', text)
		text = re.sub(r' >(?!=)', '>', text)
		text = re.sub(r'\)=default\b', ') = default', text)
		return text

	def template_line(self, node):
		template_params = node.find('templateparamlist')
		if template_params is None:
			return ''
		params = []
		for param in template_params.findall('param'):
			param_text = text_of(param.find('type'))
			if param.findtext('declname'):
				param_text += ' ' + param.findtext('declname')
			if param.find('defval') is not None:
				param_text += ' = ' + text_of(param.find('defval'))
			params.append(self.clean(param_text))
		return 'template<' + ', '.join(params) + '>\n'

	def function(self, name, node):
		text = self.template_line(node)
		if node.get('static') == 'yes':
			text += 'static '
		if node.get('constexpr') == 'yes':
			text += 'constexpr '
		if node.get('explicit') == 'yes':
			text += 'explicit '
		return_type = self.clean(text_of(node.find('type')))
		if return_type:
			text += return_type + ' '
		text += name + self.clean(node.findtext('argsstring') or '')
		requires_node = node.find('requiresclause')
		if requires_node is not None:
			req_text = self.clean(text_of(requires_node))
			if req_text:
				text += '\n    requires ' + req_text
		return text + ';'

	def typedef(self, name, node):
		return 'using {} = {};'.format(name, self.clean(text_of(node.find('type'))))

	def variable(self, name, node):
		prefix = ''
		if node.get('static') == 'yes':
			prefix += 'static '
		if node.get('constexpr') == 'yes':
			prefix += 'constexpr '
		type_text = self.clean(text_of(node.find('type')))
		argsstring = self.clean(node.findtext('argsstring') or '')
		if '(*)' in type_text:
			# Function pointer member
			decl = type_text.replace('(*)', '(*' + name + ')') + argsstring
		else:
			decl = type_text + ' ' + name + argsstring
		init = node.find('initializer')
		if init is not None:
			init_text = self.clean(text_of(init))
			if init_text and '\n' not in init_text and len(init_text) <= 80:
				if not init_text.startswith('='):
					init_text = '= ' + init_text
				decl += ' ' + init_text
		return prefix + decl + ';'

	def enum(self, name, node):
		base_type = self.clean(text_of(node.find('type')))
		header = ('enum class ' if node.get('strong') == 'yes' else 'enum ') + name
		if base_type:
			header += ' : ' + base_type
		values = node.findall('enumvalue')
		if not values:
			return header + ' {};'
		lines = [header, '{']
		for value in values:
			initializer = text_of(value.find('initializer')).strip()
			comment = re.sub(r'\s+', ' ', description_node_text(value.find('briefdescription'))).strip()
			comment_suffix = ' // ' + comment if comment else ''
			lines.append('    ' + value.findtext('name') + (' ' + initializer if initializer else '') + ',' + comment_suffix)
		lines.append('};')
		return '\n'.join(lines)

	def compound_header(self, entry):
		node = entry.node
		text = self.template_line(node)
		text += entry.kind + ' ' + entry.name.replace(',', ', ') + ';'
		return text

	def define(self, name, node):
		if node.find('param') is not None:
			params = [param.findtext('defname') for param in node.findall('param')]
			return '#define {}({})'.format(name, ', '.join(params))
		init = text_of(node.find('initializer')).strip()
		return '#define {} {}'.format(name, init) if init else '#define {}'.format(name)

def format_member_code(kind, name, node, signature_writer):
	if kind == 'function':
		return signature_writer.function(name, node)
	if kind == 'typedef':
		return signature_writer.typedef(name, node)
	if kind == 'enum':
		return signature_writer.enum(name, node)
	if kind == 'define':
		return signature_writer.define(name, node)
	return signature_writer.variable(name, node)

def format_description(node, writer):
	brief = writer.write(node.find('briefdescription'))
	detailed = writer.write(node.find('detaileddescription'))
	description = brief + '\n\n' + detailed if brief and detailed else (brief or detailed)
	return re.sub(r'\n{3,}', '\n\n', description).strip()

def next_slug(base_slug, used_slugs):
	count = used_slugs.get(base_slug, 0)
	used_slugs[base_slug] = count + 1
	return base_slug if count == 0 else '{}_{}'.format(base_slug, count)

def register_page_links(page, entries, links):
	used_slugs = {}
	for entry in entries:
		if entry.kind in ('class', 'struct'):
			slug = next_slug(slugify(entry.name), used_slugs)
			links.setdefault(entry.node.get('id'), '{}.md#{}'.format(page, slug))
			seen_members = set()
			for member in entry.members:
				if member.name not in seen_members:
					seen_members.add(member.name)
					m_slug = next_slug(slugify(member.name), used_slugs)
					links.setdefault(member.node.get('id'), '{}.md#{}'.format(page, m_slug))
				else:
					# Overloads share the heading of the first overload
					first_id = next(m.node.get('id') for m in entry.members if m.name == member.name)
					links.setdefault(member.node.get('id'), links[first_id])
		else:
			if entry.node.get('id') not in links:
				# Group top-level overloads by name
				first_id = next(e.node.get('id') for e in entries if e.name == entry.name and e.kind not in ('class', 'struct'))
				if first_id == entry.node.get('id'):
					slug = next_slug(slugify(entry.name), used_slugs)
					links.setdefault(entry.node.get('id'), '{}.md#{}'.format(page, slug))
				else:
					links.setdefault(entry.node.get('id'), links[first_id])

def write_grouped_items(lines, items, heading_level, writer, signature_writer):
	names = []
	for item in items:
		if item.name not in names:
			names.append(item.name)

	for name in names:
		heading = '`{}`'.format(name) if re.search(r'[^\w]', name) else name
		lines += ['{} {}'.format(heading_level, heading), '']

		groups = []
		for item in items:
			if item.name != name:
				continue
			description = format_description(item.node, writer)
			code = format_member_code(item.kind, item.name, item.node, signature_writer)

			if groups and groups[-1][1] == description:
				groups[-1][0].append(code)
			else:
				groups.append(([code], description))

		for codes, description in groups:
			separator = '\n\n' if any('\n' in code for code in codes) else '\n'
			lines += ['```cpp', separator.join(codes), '```', '']
			if description:
				lines += [description, '']

def write_page(output_dir, page, include_path, entries, file_description, writer, signature_writer):
	lines = ['# {}'.format(include_path), '', '```cpp', '#include "{}"'.format(include_path), '```', '']
	if file_description is not None:
		description = format_description(file_description, writer)
		if description:
			lines += [description, '']

	emitted_top_names = set()
	for entry in entries:
		if entry.kind in ('class', 'struct'):
			lines += ['## {}'.format(entry.name), '']
			lines += ['```cpp', signature_writer.compound_header(entry), '```', '']
			description = format_description(entry.node, writer)
			if description:
				lines += [description, '']
			if entry.members:
				write_grouped_items(lines, entry.members, '###', writer, signature_writer)
		else:
			if entry.name in emitted_top_names:
				continue
			emitted_top_names.add(entry.name)
			same_name = [e for e in entries if e.kind not in ('class', 'struct') and e.name == entry.name]
			write_grouped_items(lines, same_name, '##', writer, signature_writer)

	with open(os.path.join(output_dir, page + '.md'), 'w') as f:
		f.write('\n'.join(lines))

def write_index(output_dir, pages):
	lines = ['# API reference', '', 'Each page lists the API of one public header.', '', '| Header | Entries |', '| --- | --- |']
	for page, include_path, count in sorted(pages, key=lambda p: p[1]):
		lines.append('| [`{}`]({}.md) | {} |'.format(include_path, page, count))
	lines.append('')

	with open(os.path.join(output_dir, 'index.md'), 'w') as f:
		f.write('\n'.join(lines))

def main():
	run_doxygen()

	entries, file_descriptions = collect_entries(os.path.join(ROOT_DIR, DOXYGEN_OUTPUT_DIR, 'xml'))

	page_entries = {}
	include_paths = {}
	page_files = {}
	for entry in entries:
		page = page_name_of_header(entry.file)
		include_paths[page] = entry.file[len('includes/'):]
		page_files[page] = entry.file
		page_entries.setdefault(page, []).append(entry)

	links = {}
	for page, page_entry_list in sorted(page_entries.items()):
		register_page_links(page, page_entry_list, links)

	# The output folder holds generated pages only
	output_dir = os.path.join(ROOT_DIR, API_OUTPUT_DIR)
	if os.path.exists(output_dir):
		shutil.rmtree(output_dir)
	os.makedirs(output_dir)

	writer = DescriptionWriter(links)
	signature_writer = SignatureWriter()
	pages = []
	for page, page_entry_list in sorted(page_entries.items()):
		write_page(output_dir, page, include_paths[page], page_entry_list, file_descriptions.get(page_files.get(page)), writer, signature_writer)
		entry_count = sum(1 + len(e.members) for e in page_entry_list)
		pages.append((page, include_paths[page], entry_count))

	write_index(output_dir, pages)
	print('Wrote {} pages in {}'.format(len(pages) + 1, API_OUTPUT_DIR))

if __name__ == '__main__':
	main()
