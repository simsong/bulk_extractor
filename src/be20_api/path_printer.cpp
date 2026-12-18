#include "config.h"

#include "path_printer.h"
#include "scanner_params.h"
#include "scanner_set.h"
#include "utils.h"
#include "formatter.h"

#include <algorithm>
#include <memory>
#include <string_view>

std::string PrintOptions::get(std::string key, std::string default_) const
{
    auto search = this->find(key);
    if (search != this->end()) {
        return search->second;
    }
    return default_;
}


void PrintOptions::add_rfc822_header(std::ostream &os,std::string line)
{
    size_t colon = line.find(":");
    if (colon==std::string::npos){
        os << "HTTP/1.1 502 Malformed HTTP request" << HTTP_EOL;
        return;
    }
    std::string name = line.substr(0,colon);
    std::string val  = line.substr(colon+1);
    while(val.size()>0 && (val[0]==' '||val[0]=='\t')) val = val.substr(1);
    (*this)[name]=val;
}


/**
 * lowerstr - Turns an ASCII string into all lowercase case (should be UTF-8)
 */

std::string path_printer::lowerstr(const std::string str)
{
    std::string ret;
    for (auto ch:str){
	ret.push_back(static_cast<char>(tolower(static_cast<unsigned char>(ch))));
    }
    return ret;
}



/***************************************************************************************
 *** PATH PRINTER - Used by bulk_extractor for printing pages associated with a path ***
 ***************************************************************************************/

/* Get the next token from the path. Tokens are separated by dashes.
 * NOTE: modifies argument
 */
std::string path_printer::get_and_remove_token(std::string &path)
{
    while(path[0]=='-'){
	path = path.substr(1); // remove any leading dashes.
    }
    size_t dash = path.find('-');	// find next dash
    if (dash==std::string::npos){		// no string; return the rest
        std::string prefix = path;
	path = "";
	return prefix;
    }
    std::string prefix = path.substr(0,dash);
    path = path.substr(dash+1);
    return prefix;
}

path_printer::path_printer(scanner_set &ss_, abstract_image_reader *reader_, std::ostream &os_, size_t decoder_read_size_,
                           size_t replay_bytes_):
    ss(ss_),
    reader(reader_),
    decoder_read_size(decoder_read_size_),
    replay_bytes(replay_bytes_),
    out(os_)
{
    ss.phase_scan();                   // advance to phase scan
}


void path_printer::process_sp(const scanner_params &sp) const
{
    /* 1. Get next token
     * 2a  if prefix part is a number, skip forward that much in sbuf and repeat.
     * 2b  if the prefix is PRINT, print the buffer
     * 2c. if next part is a string, strip it and run that scanner. It will make a recursive call.
           when recurse() is called, it should call the this path_printer recursively!
     * 3. When we print, throw an exception following the printing to prevent continued analysis of buffer.
     * 4. display_path catches completion after the recursive calls and their buffers unwind.
     */

    std::string new_path = sp.pp_path;
    std::string prefix = get_and_remove_token(new_path);

    /* Time to print ?*/
    if (prefix.size()==0 || prefix==PRINT || (prefix=="0" && new_path=="PRINT")){

	uint64_t print_start = 0;
	uint64_t content_length = 0;

        const auto it2 = sp.pp_po->find("Range");
	if (it2!=sp.pp_po->end()){
	    if (it2->second.compare(0, 6, "bytes=") == 0){
		size_t dash = it2->second.find('-');
                std::string v1 = it2->second.substr(6,dash-6);
                if (dash != std::string::npos) {
                    const auto last = stoi64(it2->second.substr(dash + 1));
                    print_start = stoi64(v1);
                    if (last >= 0 && static_cast<uint64_t>(last) >= print_start)
                        content_length = static_cast<uint64_t>(last) - print_start + 1;
                }
	    }
	} else {
            print_start = 0;
            content_length = stoi64( sp.pp_po->get(CONTENT_LENGTH, DEFAULT_CONTENT_LENGTH));
        }

        if (sp.pp_po->content_length != 0) {
            content_length = sp.pp_po->content_length;
        }
        const uint64_t available = sp.sbuf->bufsize - std::min<uint64_t>(print_start, sp.sbuf->bufsize);
        content_length = std::min(content_length, available);

	switch (sp.pp_po->print_mode){
	case PrintOptions::MODE_HTTP:
	    out << "Content-Length: "		<< content_length  << PrintOptions::HTTP_EOL;
            if (content_length) {
                out << "Content-Range: bytes " << print_start << "-" << print_start + content_length - 1;
            } else {
                out << "Content-Range: bytes */" << sp.sbuf->bufsize;
            }
            out << PrintOptions::HTTP_EOL << "X-Range-Available: bytes ";
            if (sp.sbuf->bufsize) out << "0-" << sp.sbuf->bufsize - 1;
            else out << "*/0";
            out << PrintOptions::HTTP_EOL;
	    out << PrintOptions::HTTP_EOL;
	    sp.sbuf->raw_dump(out, print_start, content_length); // send to stdout as binary
	    break;
	case PrintOptions::MODE_RAW:
	    out << content_length << PrintOptions::HTTP_EOL;
	    sp.sbuf->raw_dump(out, print_start, content_length); // send to stdout as binary
	    break;
	case PrintOptions::MODE_HEX:
	    sp.sbuf->hex_dump(out, print_start, content_length);
	    break;
	case PrintOptions::MODE_NONE:
	    break;
	}
        throw path_printer_finished();   // our job here is done
    }
    /* If we are in an offset block, process recursively with the offset */
    if (isdigit(static_cast<unsigned char>(prefix[0]))){
	size_t offset = stoi64(std::move(prefix));
	if ( offset > sp.sbuf->bufsize ){
            throw std::runtime_error(Formatter() << "Error: " << new_path << " only has "
                                     << sp.sbuf->bufsize << " bytes; can't offset to " << offset);
	}
        std::unique_ptr<sbuf_t> child(sp.sbuf->new_slice(pos0_t(new_path), offset, sp.sbuf->bufsize - offset));
        scanner_params sp2(sp, child.get(), new_path);
        process_sp(sp2);
	return;
    }
    /* Find the scanner and use it */
    auto *s = sp.ss->get_scanner_by_name(lowerstr(prefix));
    if (!s) throw scanner_set::NoSuchScanner(prefix);
    std::unique_ptr<sbuf_t> child(sp.sbuf->new_slice(pos0_t(), 0, sp.sbuf->bufsize));
    scanner_params sp2(sp, child.get(), new_path);
    (*s)(sp2);
}

/**
 * process_path uses the scanners to decode the path for the purpose of
 * decoding the image data and extracting the information.
 */

void path_printer::display_path(std::string path, const PrintOptions &po) const
{
    if (reader == nullptr) {
	if (po.http_mode) {
	    out << "HTTP/1.1 502 Filename not provided" << PrintOptions::HTTP_EOL << PrintOptions::HTTP_EOL;
	} else {
            out << "Filename not provided\n";
	}
        return;
    }

    std::string  prefix = get_and_remove_token(path);
    const uint64_t offset = stoi64(prefix);
    // Limit named decoder calls and the offset frames between them before reading the image.
    const uint64_t depth_limit = ss.configured_max_depth();
    const auto segments = static_cast<uint64_t>(std::count(path.begin(), path.end(), '-'));
    if (segments > 2 * depth_limit + 1)
        throw PrintOptions::limit_exceeded("Path replay exceeds recursion depth");
    uint64_t decoders = 0;
    std::string_view rest(path);
    while (!rest.empty()) {
        const auto dash = rest.find('-');
        const auto token = rest.substr(0, dash);
        if (!token.empty() && token != PRINT && !isdigit(static_cast<unsigned char>(token.front())) &&
            ++decoders > depth_limit)
            throw PrintOptions::limit_exceeded("Path replay exceeds recursion depth");
        if (dash == std::string_view::npos) break;
        rest.remove_prefix(dash + 1);
    }
    const auto steps = "-" + lowerstr(path) + "-";
    size_t read_size = po.process_path_bufsize;
    if (steps.find("-lzfse-") != std::string::npos || steps.find("-decmpfs-") != std::string::npos) {
        read_size = decoder_read_size;
    }
    const int64_t image_size = reader->image_size();
    if (image_size >= 0) {
        const auto size = static_cast<uint64_t>(image_size);
        read_size = std::min<uint64_t>(read_size, size - std::min(offset, size));
    }
    std::unique_ptr<sbuf_t> storage(sbuf_t::sbuf_malloc(pos0_t("", offset), read_size, read_size));
    const ssize_t count = read_size ? reader->pread(storage->malloc_buf(), read_size, offset) : 0;
    if (count < 0) {
        out << strerror(errno) << " (Read Error)\n";
        return;
    }
    const sbuf_t input(*storage, 0, static_cast<size_t>(count));

    /* make up a feature recorder set and with a disabled feature recorder.
     * Then we call the path printer, which throws an exception after the printing
     * to prevent further printing.
     *
     * The printer is called when a PRINT token is found in the
     * forensic path, so that has to be added.
     */
    feature_recorder_set::flags_t flags;
    flags.disabled = true;
    flags.no_alert = true;
    scanner_config sc;                  // defaults to NO_INPUT, NO_OUTPUT
    sc.dedupe_mode = scanner_config::dedupe_mode_t::NONE; // each explicit path must be replayable

    /* When we recurse, we store the path we are decoding and the print options in the scanner_params */

    feature_recorder_set fs(flags, sc);
    scanner_params sp(sc, &ss, this, scanner_params::phase_t::PHASE_SCAN, &input);
    sp.pp_po   = &po;
    sp.pp_path = path+"-PRINT";
    try {
        process_sp(sp);
    } catch (const path_printer_finished &) {
        return;
    }
    throw std::runtime_error("Cannot replay forensic path " + prefix + "-" + path + " within the input window");
}


/**
 * process a path for a given filename.
 * Opens the image and calls the function above.
 * Also implements HTTP server with "-http" option.
 * Feature recorders disabled.
 */
void path_printer::process_path(std::string path)
{
    /* Just get a path and display it */

    PrintOptions po;
    po.decoded_bytes_remaining = replay_bytes;
    if (ends_with(path,"/r")) {
	path = path.substr(0,path.size()-2);
	po.print_mode = PrintOptions::MODE_RAW;
    }
    if (ends_with(path,"/h")) {
	path = path.substr(0,path.size()-2);
	po.print_mode = PrintOptions::MODE_HEX;
    }

    /* See if there is an extent */
    size_t colon = path.find(':');
    if (colon != std::string::npos) {
        po.content_length = stoi64( path.substr(colon+1) );
        path.resize(colon);
    }

    display_path(path, po);
}


void path_printer::process_interactive(std::istream &is)
{
    out << "Path Interactive Mode: (enter '.' to abort)\n";
    std::string path;
    while (!is.eof()) {
        if (!getline(is, path)) break;
        if (path==".") break;
        PrintOptions po;
        po.decoded_bytes_remaining = replay_bytes;
        po.print_mode = PrintOptions::MODE_HEX;
        try {
            display_path(path, po);
        } catch (const std::bad_alloc &) {
            out << "Insufficient memory to replay path\n";
        } catch (const scanner_set::NoSuchScanner &error) {
            out << "Unknown scanner: " << error.what() << '\n';
        } catch (const std::runtime_error &error) {
            out << error.what() << '\n';
        }
        out.flush();
    }
    return;
}

void path_printer::process_http(std::istream &is)
{
    while (!is.eof()) {
        /* get the HTTP query */
        std::string line;		// the specific query
        PrintOptions po;
        po.decoded_bytes_remaining = replay_bytes;
        po.http_mode  = true;
        po.print_mode = PrintOptions::MODE_HTTP;	// options for this query

        getline(is, line);
        truncate_at(line,'\r');         // truncate at \r if we end with \r\n
        if (line.substr(0,4)!="GET "){
            out << "HTTP/1.1 501 Method not implemented" << PrintOptions::HTTP_EOL << PrintOptions::HTTP_EOL;
            return;
        }
        size_t space = line.find(" HTTP/1.1");
        if (space==std::string::npos){
            out << "HTTP/1.1 501 Only HTTP/1.1 is implemented" << PrintOptions::HTTP_EOL << PrintOptions::HTTP_EOL;
            return;
        }
        std::string p2 = line.substr(4,space-4);

        /* Get the additional header options */
        do {
            if (!getline(is,line)) return;
            truncate_at(line,'\r');
            if (line.size()==0) break;         // newline
            po.add_rfc822_header(out, line);
        } while(true);

        /* Process some specific URLs */
        if (p2=="/info" && reader){
            out << "X-Image-Size: " << reader->image_size() << PrintOptions::HTTP_EOL;
            out << "X-Image-Filename: " << reader->image_fname() << PrintOptions::HTTP_EOL;
            out << "Content-Length: 0" << PrintOptions::HTTP_EOL;
            out << PrintOptions::HTTP_EOL << std::flush;
            continue;
        }

        /* Ready to go with path and options */
        if (!p2.empty() && p2.front() == '/') p2.erase(0, 1);
        try {
            display_path(p2, po);
        } catch (const std::bad_alloc &) {
            out << "HTTP/1.1 503 Insufficient memory" << PrintOptions::HTTP_EOL
                << "Content-Length: 0" << PrintOptions::HTTP_EOL << PrintOptions::HTTP_EOL;
        } catch (const PrintOptions::limit_exceeded &) {
            out << "HTTP/1.1 413 Replay limit exceeded" << PrintOptions::HTTP_EOL
                << "Content-Length: 0" << PrintOptions::HTTP_EOL << PrintOptions::HTTP_EOL;
        } catch (const scanner_set::NoSuchScanner &) {
            out << "HTTP/1.1 404 Unknown scanner" << PrintOptions::HTTP_EOL
                << "Content-Length: 0" << PrintOptions::HTTP_EOL << PrintOptions::HTTP_EOL;
        } catch (const std::runtime_error &) {
            out << "HTTP/1.1 404 Path unavailable" << PrintOptions::HTTP_EOL
                << "Content-Length: 0" << PrintOptions::HTTP_EOL << PrintOptions::HTTP_EOL;
        }
        out.flush();
    }
}
