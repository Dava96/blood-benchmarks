// JSON benchmark harness for Go standard library encoding/json.
// Build with: GOAMD64=v3 go build -o go-json .
// Run 1T with: GOMAXPROCS=1 taskset -c 2 ./go-json <mode> <path> <iters>
package main

import (
	"bytes"
	"encoding/json"
	"fmt"
	"io"
	"math"
	"os"
	"strconv"
)

type stats struct {
	objs     uint64
	arrs     uint64
	keys     uint64
	strs     uint64
	nums     uint64
	trues    uint64
	falses   uint64
	nulls    uint64
	keyBytes uint64
	strBytes uint64
	keyHash  uint64
	strHash  uint64
	numBits  uint64
}

func fnv1aString(s string) uint64 {
	var h uint64 = 14695981039346656037
	for i := 0; i < len(s); i++ {
		h = (h ^ uint64(s[i])) * 1099511628211
	}
	return h
}

func walkAny(v any, st *stats) {
	switch x := v.(type) {
	case nil:
		st.nulls++
	case bool:
		if x {
			st.trues++
		} else {
			st.falses++
		}
	case float64:
		st.nums++
		st.numBits += math.Float64bits(x)
	case string:
		st.strs++
		st.strBytes += uint64(len(x))
		st.strHash += fnv1aString(x)
	case []any:
		st.arrs++
		for _, elem := range x {
			walkAny(elem, st)
		}
	case map[string]any:
		st.objs++
		for k, val := range x {
			st.keys++
			st.keyBytes += uint64(len(k))
			st.keyHash += fnv1aString(k)
			walkAny(val, st)
		}
	default:
		fmt.Fprintf(os.Stderr, "unexpected type %T\n", v)
		os.Exit(1)
	}
}

func runDecoder(data []byte, st *stats) error {
	dec := json.NewDecoder(bytes.NewReader(data))
	var stack []bool // true = object, false = array
	expectKey := false
	roots := 0
	for {
		tok, err := dec.Token()
		if err == io.EOF {
			if len(stack) != 0 || roots != 1 {
				return fmt.Errorf("unexpected eof (depth=%d roots=%d)", len(stack), roots)
			}
			return nil
		}
		if err != nil {
			return err
		}
		switch t := tok.(type) {
		case json.Delim:
			switch t {
			case '{':
				if len(stack) == 0 {
					roots++
				}
				st.objs++
				stack = append(stack, true)
				expectKey = true
			case '}':
				stack = stack[:len(stack)-1]
				expectKey = len(stack) > 0 && stack[len(stack)-1]
			case '[':
				if len(stack) == 0 {
					roots++
				}
				st.arrs++
				stack = append(stack, false)
				expectKey = false
			case ']':
				stack = stack[:len(stack)-1]
				expectKey = len(stack) > 0 && stack[len(stack)-1]
			}
		case string:
			if expectKey {
				st.keys++
				st.keyBytes += uint64(len(t))
				st.keyHash += fnv1aString(t)
				expectKey = false
			} else {
				if len(stack) == 0 {
					roots++
				}
				st.strs++
				st.strBytes += uint64(len(t))
				st.strHash += fnv1aString(t)
				expectKey = len(stack) > 0 && stack[len(stack)-1]
			}
		case float64:
			if len(stack) == 0 {
				roots++
			}
			st.nums++
			st.numBits += math.Float64bits(t)
			expectKey = len(stack) > 0 && stack[len(stack)-1]
		case bool:
			if len(stack) == 0 {
				roots++
			}
			if t {
				st.trues++
			} else {
				st.falses++
			}
			expectKey = len(stack) > 0 && stack[len(stack)-1]
		case nil:
			if len(stack) == 0 {
				roots++
			}
			st.nulls++
			expectKey = len(stack) > 0 && stack[len(stack)-1]
		}
	}
}

// ── Typed schemas matching serde-rs/json-benchmark & bench/jsonbench/schema.blood ──

type Canada struct {
	Type     string    `json:"type"`
	Features []Feature `json:"features"`
}

type Feature struct {
	Type       string            `json:"type"`
	Properties map[string]string `json:"properties"`
	Geometry   Geometry          `json:"geometry"`
}

type Geometry struct {
	Type        string       `json:"type"`
	Coordinates [][][2]float32 `json:"coordinates"`
}

func objTypeID(s string) uint64 {
	switch s {
	case "FeatureCollection":
		return 1
	case "Feature":
		return 2
	case "Polygon":
		return 3
	}
	return 0
}

func runTypedCanada(data []byte, iters uint64) error {
	var types, features, props, pkb, pvb, rings, points, latBits, lonBits uint64
	for i := uint64(0); i < iters; i++ {
		var c Canada
		if err := json.Unmarshal(data, &c); err != nil {
			return err
		}
		types += objTypeID(c.Type)
		features += uint64(len(c.Features))
		for fi := range c.Features {
			f := &c.Features[fi]
			types += objTypeID(f.Type)
			props += uint64(len(f.Properties))
			for k, v := range f.Properties {
				pkb += uint64(len(k))
				pvb += uint64(len(v))
			}
			types += objTypeID(f.Geometry.Type)
			rings += uint64(len(f.Geometry.Coordinates))
			for _, ring := range f.Geometry.Coordinates {
				points += uint64(len(ring))
				for _, pt := range ring {
					latBits += uint64(math.Float32bits(pt[0]))
					lonBits += uint64(math.Float32bits(pt[1]))
				}
			}
		}
	}
	fmt.Printf("iters=%d types=%d features=%d props=%d pkb=%d pvb=%d rings=%d points=%d lat_bits=%016x lon_bits=%016x\n",
		iters, types, features, props, pkb, pvb, rings, points, latBits, lonBits)
	return nil
}

type CitmCatalog struct {
	AreaNames                map[uint32]string   `json:"areaNames"`
	AudienceSubCategoryNames map[uint32]string   `json:"audienceSubCategoryNames"`
	BlockNames               map[uint32]string   `json:"blockNames"`
	Events                   map[uint32]Event    `json:"events"`
	Performances             []Performance       `json:"performances"`
	SeatCategoryNames        map[uint32]string   `json:"seatCategoryNames"`
	SubTopicNames            map[uint32]string   `json:"subTopicNames"`
	SubjectNames             map[uint32]string   `json:"subjectNames"`
	TopicNames               map[uint32]string   `json:"topicNames"`
	TopicSubTopics           map[uint32][]uint32 `json:"topicSubTopics"`
	VenueNames               map[string]string   `json:"venueNames"`
}

type Event struct {
	Description *struct{} `json:"description"`
	ID          uint32    `json:"id"`
	Logo        *string   `json:"logo"`
	Name        string    `json:"name"`
	SubTopicIDs []uint32  `json:"subTopicIds"`
	SubjectCode *struct{} `json:"subjectCode"`
	Subtitle    *struct{} `json:"subtitle"`
	TopicIDs    []uint32  `json:"topicIds"`
}

type Performance struct {
	EventID        uint32         `json:"eventId"`
	ID             uint32         `json:"id"`
	Logo           *string        `json:"logo"`
	Name           *struct{}      `json:"name"`
	Prices         []Price        `json:"prices"`
	SeatCategories []SeatCategory `json:"seatCategories"`
	SeatMapImage   *struct{}      `json:"seatMapImage"`
	Start          uint64         `json:"start"`
	VenueCode      string         `json:"venueCode"`
}

type Price struct {
	Amount                uint32 `json:"amount"`
	AudienceSubCategoryID uint32 `json:"audienceSubCategoryId"`
	SeatCategoryID        uint32 `json:"seatCategoryId"`
}

type SeatCategory struct {
	Areas          []Area `json:"areas"`
	SeatCategoryID uint32 `json:"seatCategoryId"`
}

type Area struct {
	AreaID   uint32     `json:"areaId"`
	BlockIDs []struct{} `json:"blockIds"`
}

func sumIDMapStr(m map[uint32]string, entries, idSum, strB *uint64) {
	*entries += uint64(len(m))
	for k, v := range m {
		*idSum += uint64(k)
		*strB += uint64(len(v))
	}
}

func runTypedCitm(data []byte, iters uint64) error {
	var entries, idSum, strB, perfs, prices, scats, areas uint64
	for i := uint64(0); i < iters; i++ {
		var c CitmCatalog
		if err := json.Unmarshal(data, &c); err != nil {
			return err
		}
		sumIDMapStr(c.AreaNames, &entries, &idSum, &strB)
		sumIDMapStr(c.AudienceSubCategoryNames, &entries, &idSum, &strB)
		sumIDMapStr(c.BlockNames, &entries, &idSum, &strB)
		sumIDMapStr(c.SeatCategoryNames, &entries, &idSum, &strB)
		sumIDMapStr(c.SubTopicNames, &entries, &idSum, &strB)
		sumIDMapStr(c.SubjectNames, &entries, &idSum, &strB)
		sumIDMapStr(c.TopicNames, &entries, &idSum, &strB)
		entries += uint64(len(c.VenueNames))
		for k, v := range c.VenueNames {
			strB += uint64(len(k) + len(v))
		}
		entries += uint64(len(c.Events))
		for k, ev := range c.Events {
			idSum += uint64(k) + uint64(ev.ID)
			strB += uint64(len(ev.Name))
			if ev.Logo != nil {
				strB += uint64(len(*ev.Logo))
			}
			for _, x := range ev.SubTopicIDs {
				idSum += uint64(x)
			}
			for _, x := range ev.TopicIDs {
				idSum += uint64(x)
			}
		}
		entries += uint64(len(c.TopicSubTopics))
		for k, vs := range c.TopicSubTopics {
			idSum += uint64(k)
			for _, x := range vs {
				idSum += uint64(x)
			}
		}
		perfs += uint64(len(c.Performances))
		for pi := range c.Performances {
			pf := &c.Performances[pi]
			idSum += uint64(pf.ID) + uint64(pf.EventID) + pf.Start
			strB += uint64(len(pf.VenueCode))
			if pf.Logo != nil {
				strB += uint64(len(*pf.Logo))
			}
			prices += uint64(len(pf.Prices))
			for _, pr := range pf.Prices {
				idSum += uint64(pr.Amount) + uint64(pr.AudienceSubCategoryID) + uint64(pr.SeatCategoryID)
			}
			scats += uint64(len(pf.SeatCategories))
			for si := range pf.SeatCategories {
				sc := &pf.SeatCategories[si]
				idSum += uint64(sc.SeatCategoryID)
				areas += uint64(len(sc.Areas))
				for _, ar := range sc.Areas {
					idSum += uint64(ar.AreaID)
				}
			}
		}
	}
	fmt.Printf("iters=%d entries=%d perfs=%d prices=%d scats=%d areas=%d str_b=%d id_sum=%016x\n",
		iters, entries, perfs, prices, scats, areas, strB, idSum)
	return nil
}

type HexColor uint32

func (h *HexColor) UnmarshalJSON(b []byte) error {
	if len(b) != 8 || b[0] != '"' || b[7] != '"' {
		return fmt.Errorf("bad color %q", string(b))
	}
	var v uint32
	for i := 1; i < 7; i++ {
		c := b[i]
		var d uint32
		switch {
		case c >= '0' && c <= '9':
			d = uint32(c - '0')
		case c >= 'A' && c <= 'F':
			d = uint32(c-'A') + 10
		case c >= 'a' && c <= 'f':
			d = uint32(c-'a') + 10
		default:
			return fmt.Errorf("bad color hex %q", string(b))
		}
		v = (v << 4) | d
	}
	*h = HexColor(v)
	return nil
}

type Twitter struct {
	Statuses       []Status       `json:"statuses"`
	SearchMetadata SearchMetadata `json:"search_metadata"`
}

type Status struct {
	Metadata             Metadata       `json:"metadata"`
	CreatedAt            string         `json:"created_at"`
	ID                   uint64         `json:"id"`
	IDStr                uint64         `json:"id_str,string"`
	Text                 string         `json:"text"`
	Source               string         `json:"source"`
	Truncated            bool           `json:"truncated"`
	InReplyToStatusID    *uint64        `json:"in_reply_to_status_id"`
	InReplyToStatusIDStr *uint64        `json:"in_reply_to_status_id_str,string"`
	InReplyToUserID      *uint32        `json:"in_reply_to_user_id"`
	InReplyToUserIDStr   *uint32        `json:"in_reply_to_user_id_str,string"`
	InReplyToScreenName  *string        `json:"in_reply_to_screen_name"`
	User                 User           `json:"user"`
	Geo                  *struct{}      `json:"geo"`
	Coordinates          *struct{}      `json:"coordinates"`
	Place                *struct{}      `json:"place"`
	Contributors         *struct{}      `json:"contributors"`
	RetweetedStatus      *Status        `json:"retweeted_status"`
	RetweetCount         uint32         `json:"retweet_count"`
	FavoriteCount        uint32         `json:"favorite_count"`
	Entities             StatusEntities `json:"entities"`
	Favorited            bool           `json:"favorited"`
	Retweeted            bool           `json:"retweeted"`
	PossiblySensitive    *bool          `json:"possibly_sensitive"`
	Lang                 string         `json:"lang"`
}

type Metadata struct {
	ResultType      string `json:"result_type"`
	ISOLanguageCode string `json:"iso_language_code"`
}

type User struct {
	ID                             uint32       `json:"id"`
	IDStr                          uint32       `json:"id_str,string"`
	Name                           string       `json:"name"`
	ScreenName                     string       `json:"screen_name"`
	Location                       string       `json:"location"`
	Description                    string       `json:"description"`
	URL                            *string      `json:"url"`
	Entities                       UserEntities `json:"entities"`
	Protected                      bool         `json:"protected"`
	FollowersCount                 uint32       `json:"followers_count"`
	FriendsCount                   uint32       `json:"friends_count"`
	ListedCount                    uint32       `json:"listed_count"`
	CreatedAt                      string       `json:"created_at"`
	FavouritesCount                uint32       `json:"favourites_count"`
	UTCOffset                      *int32       `json:"utc_offset"`
	TimeZone                       *string      `json:"time_zone"`
	GeoEnabled                     bool         `json:"geo_enabled"`
	Verified                       bool         `json:"verified"`
	StatusesCount                  uint32       `json:"statuses_count"`
	Lang                           string       `json:"lang"`
	ContributorsEnabled            bool         `json:"contributors_enabled"`
	IsTranslator                   bool         `json:"is_translator"`
	IsTranslationEnabled           bool         `json:"is_translation_enabled"`
	ProfileBackgroundColor         HexColor     `json:"profile_background_color"`
	ProfileBackgroundImageURL      string       `json:"profile_background_image_url"`
	ProfileBackgroundImageURLHTTPS string       `json:"profile_background_image_url_https"`
	ProfileBackgroundTile          bool         `json:"profile_background_tile"`
	ProfileImageURL                string       `json:"profile_image_url"`
	ProfileImageURLHTTPS           string       `json:"profile_image_url_https"`
	ProfileBannerURL               *string      `json:"profile_banner_url"`
	ProfileLinkColor               HexColor     `json:"profile_link_color"`
	ProfileSidebarBorderColor      HexColor     `json:"profile_sidebar_border_color"`
	ProfileSidebarFillColor        HexColor     `json:"profile_sidebar_fill_color"`
	ProfileTextColor               HexColor     `json:"profile_text_color"`
	ProfileUseBackgroundImage      bool         `json:"profile_use_background_image"`
	DefaultProfile                 bool         `json:"default_profile"`
	DefaultProfileImage            bool         `json:"default_profile_image"`
	Following                      bool         `json:"following"`
	FollowRequestSent              bool         `json:"follow_request_sent"`
	Notifications                  bool         `json:"notifications"`
}

type UserEntities struct {
	URL         *UserURL `json:"url"`
	Description UserURL  `json:"description"`
}

type UserURL struct {
	URLs []URL `json:"urls"`
}

type URL struct {
	URL         string   `json:"url"`
	ExpandedURL string   `json:"expanded_url"`
	DisplayURL  string   `json:"display_url"`
	Indices     [2]uint8 `json:"indices"`
}

type StatusEntities struct {
	Hashtags     []Hashtag     `json:"hashtags"`
	Symbols      []struct{}    `json:"symbols"`
	URLs         []URL         `json:"urls"`
	UserMentions []UserMention `json:"user_mentions"`
	Media        []Media       `json:"media"`
}

type Hashtag struct {
	Text    string   `json:"text"`
	Indices [2]uint8 `json:"indices"`
}

type UserMention struct {
	ScreenName string   `json:"screen_name"`
	Name       string   `json:"name"`
	ID         uint32   `json:"id"`
	IDStr      uint32   `json:"id_str,string"`
	Indices    [2]uint8 `json:"indices"`
}

type Media struct {
	ID                uint64   `json:"id"`
	IDStr             uint64   `json:"id_str,string"`
	Indices           [2]uint8 `json:"indices"`
	MediaURL          string   `json:"media_url"`
	MediaURLHTTPS     string   `json:"media_url_https"`
	URL               string   `json:"url"`
	DisplayURL        string   `json:"display_url"`
	ExpandedURL       string   `json:"expanded_url"`
	Type              string   `json:"type"`
	Sizes             Sizes    `json:"sizes"`
	SourceStatusID    *uint64  `json:"source_status_id"`
	SourceStatusIDStr *uint64  `json:"source_status_id_str,string"`
}

type Sizes struct {
	Medium Size `json:"medium"`
	Small  Size `json:"small"`
	Thumb  Size `json:"thumb"`
	Large  Size `json:"large"`
}

type Size struct {
	W      uint16 `json:"w"`
	H      uint16 `json:"h"`
	Resize string `json:"resize"`
}

type SearchMetadata struct {
	CompletedIn float32 `json:"completed_in"`
	MaxID       uint64  `json:"max_id"`
	MaxIDStr    uint64  `json:"max_id_str,string"`
	NextResults string  `json:"next_results"`
	Query       string  `json:"query"`
	RefreshURL  string  `json:"refresh_url"`
	Count       uint8   `json:"count"`
	SinceID     uint64  `json:"since_id"`
	SinceIDStr  uint64  `json:"since_id_str,string"`
}

func langID(s string) uint64 {
	switch s {
	case "zh-cn":
		return 1
	case "en":
		return 2
	case "es":
		return 3
	case "it":
		return 4
	case "ja":
		return 5
	case "zh":
		return 6
	}
	return 0
}

func sumURLs(urls []URL, ecnt, isum, sb *uint64) {
	*ecnt += uint64(len(urls))
	for i := range urls {
		u := &urls[i]
		*sb += uint64(len(u.URL) + len(u.ExpandedURL) + len(u.DisplayURL))
		*isum += uint64(u.Indices[0]) + uint64(u.Indices[1])
	}
}

func sumStatus(s *Status, scnt, ecnt, isum, sb *uint64) {
	*scnt++
	*isum += langID(s.Metadata.ISOLanguageCode) + langID(s.Lang)
	*isum += s.ID + s.IDStr + uint64(s.RetweetCount) + uint64(s.FavoriteCount)
	if s.Truncated {
		*isum += 1
	}
	if s.Favorited {
		*isum += 2
	}
	if s.Retweeted {
		*isum += 4
	}
	if s.PossiblySensitive != nil {
		if *s.PossiblySensitive {
			*isum += 8
		} else {
			*isum += 16
		}
	}
	if s.InReplyToStatusID != nil {
		*isum += *s.InReplyToStatusID
	}
	if s.InReplyToStatusIDStr != nil {
		*isum += *s.InReplyToStatusIDStr
	}
	if s.InReplyToUserID != nil {
		*isum += uint64(*s.InReplyToUserID)
	}
	if s.InReplyToUserIDStr != nil {
		*isum += uint64(*s.InReplyToUserIDStr)
	}
	if s.InReplyToScreenName != nil {
		*sb += uint64(len(*s.InReplyToScreenName))
	}
	*sb += uint64(len(s.CreatedAt) + len(s.Text) + len(s.Source))

	u := &s.User
	*isum += uint64(u.ID) + uint64(u.IDStr)
	*isum += uint64(u.FollowersCount) + uint64(u.FriendsCount)
	*isum += uint64(u.ListedCount) + uint64(u.FavouritesCount) + uint64(u.StatusesCount)
	*isum += langID(u.Lang)
	*isum += uint64(u.ProfileBackgroundColor) + uint64(u.ProfileLinkColor)
	*isum += uint64(u.ProfileSidebarBorderColor) + uint64(u.ProfileSidebarFillColor) + uint64(u.ProfileTextColor)
	if u.UTCOffset != nil {
		*isum += uint64(int64(*u.UTCOffset))
	}
	if u.Protected { *isum += 32 }
	if u.GeoEnabled { *isum += 64 }
	if u.Verified { *isum += 128 }
	if u.ContributorsEnabled { *isum += 256 }
	if u.IsTranslator { *isum += 512 }
	if u.IsTranslationEnabled { *isum += 1024 }
	if u.ProfileBackgroundTile { *isum += 2048 }
	if u.ProfileUseBackgroundImage { *isum += 4096 }
	if u.DefaultProfile { *isum += 8192 }
	if u.DefaultProfileImage { *isum += 16384 }
	if u.Following { *isum += 32768 }
	if u.FollowRequestSent { *isum += 65536 }
	if u.Notifications { *isum += 131072 }
	*sb += uint64(len(u.Name) + len(u.ScreenName) + len(u.Location))
	*sb += uint64(len(u.Description) + len(u.CreatedAt))
	*sb += uint64(len(u.ProfileBackgroundImageURL) + len(u.ProfileBackgroundImageURLHTTPS))
	*sb += uint64(len(u.ProfileImageURL) + len(u.ProfileImageURLHTTPS))
	if u.URL != nil { *sb += uint64(len(*u.URL)) }
	if u.TimeZone != nil { *sb += uint64(len(*u.TimeZone)) }
	if u.ProfileBannerURL != nil { *sb += uint64(len(*u.ProfileBannerURL)) }
	if u.Entities.URL != nil { sumURLs(u.Entities.URL.URLs, ecnt, isum, sb) }
	sumURLs(u.Entities.Description.URLs, ecnt, isum, sb)

	*ecnt += uint64(len(s.Entities.Hashtags))
	for i := range s.Entities.Hashtags {
		h := &s.Entities.Hashtags[i]
		*sb += uint64(len(h.Text))
		*isum += uint64(h.Indices[0]) + uint64(h.Indices[1])
	}
	sumURLs(s.Entities.URLs, ecnt, isum, sb)
	*ecnt += uint64(len(s.Entities.UserMentions))
	for i := range s.Entities.UserMentions {
		m := &s.Entities.UserMentions[i]
		*sb += uint64(len(m.ScreenName) + len(m.Name))
		*isum += uint64(m.ID) + uint64(m.IDStr) + uint64(m.Indices[0]) + uint64(m.Indices[1])
	}
	*ecnt += uint64(len(s.Entities.Media))
	for i := range s.Entities.Media {
		md := &s.Entities.Media[i]
		*isum += md.ID + md.IDStr + uint64(md.Indices[0]) + uint64(md.Indices[1])
		*sb += uint64(len(md.MediaURL) + len(md.MediaURLHTTPS) + len(md.URL) + len(md.DisplayURL) + len(md.ExpandedURL) + len(md.Type))
		*isum += uint64(md.Sizes.Medium.W) + uint64(md.Sizes.Medium.H)
		*isum += uint64(md.Sizes.Small.W) + uint64(md.Sizes.Small.H)
		*isum += uint64(md.Sizes.Thumb.W) + uint64(md.Sizes.Thumb.H)
		*isum += uint64(md.Sizes.Large.W) + uint64(md.Sizes.Large.H)
		if md.SourceStatusID != nil { *isum += *md.SourceStatusID }
		if md.SourceStatusIDStr != nil { *isum += *md.SourceStatusIDStr }
	}
	if s.RetweetedStatus != nil {
		sumStatus(s.RetweetedStatus, scnt, ecnt, isum, sb)
	}
}

func runTypedTwitter(data []byte, iters uint64) error {
	var scnt, ecnt, isum, sb uint64
	for i := uint64(0); i < iters; i++ {
		var t Twitter
		if err := json.Unmarshal(data, &t); err != nil {
			return err
		}
		for si := range t.Statuses {
			sumStatus(&t.Statuses[si], &scnt, &ecnt, &isum, &sb)
		}
		sm := &t.SearchMetadata
		isum += uint64(math.Float32bits(sm.CompletedIn))
		isum += sm.MaxID + sm.MaxIDStr + uint64(sm.Count) + sm.SinceID + sm.SinceIDStr
		sb += uint64(len(sm.NextResults) + len(sm.Query) + len(sm.RefreshURL))
	}
	fmt.Printf("iters=%d statuses=%d entities=%d str_b=%d isum=%016x\n",
		iters, scnt, ecnt, sb, isum)
	return nil
}

func main() {
	if len(os.Args) != 4 {
		fmt.Fprintln(os.Stderr, "usage: go-json <mode> <path> <iters>")
		os.Exit(2)
	}
	mode := os.Args[1]
	path := os.Args[2]
	iters, err := strconv.ParseUint(os.Args[3], 10, 64)
	if err != nil || iters == 0 {
		fmt.Fprintln(os.Stderr, "error: iters must be >= 1")
		os.Exit(2)
	}
	data, err := os.ReadFile(path)
	if err != nil {
		fmt.Fprintln(os.Stderr, "io error:", err)
		os.Exit(1)
	}
	switch mode {
	case "dom":
		var st stats
		for i := uint64(0); i < iters; i++ {
			var v any
			if err := json.Unmarshal(data, &v); err != nil {
				fmt.Fprintln(os.Stderr, "json error:", err)
				os.Exit(1)
			}
			walkAny(v, &st)
		}
		fmt.Printf("iters=%d objs=%d arrs=%d keys=%d strs=%d nums=%d trues=%d falses=%d nulls=%d key_bytes=%d str_bytes=%d key_hash=%016x str_hash=%016x num_bits_sum=%016x\n",
			iters, st.objs, st.arrs, st.keys, st.strs, st.nums, st.trues, st.falses, st.nulls, st.keyBytes, st.strBytes, st.keyHash, st.strHash, st.numBits)
	case "decoder":
		var st stats
		for i := uint64(0); i < iters; i++ {
			if err := runDecoder(data, &st); err != nil {
				fmt.Fprintln(os.Stderr, "json error:", err)
				os.Exit(1)
			}
		}
		fmt.Printf("iters=%d objs=%d arrs=%d keys=%d strs=%d nums=%d trues=%d falses=%d nulls=%d key_bytes=%d str_bytes=%d key_hash=%016x str_hash=%016x num_bits_sum=%016x\n",
			iters, st.objs, st.arrs, st.keys, st.strs, st.nums, st.trues, st.falses, st.nulls, st.keyBytes, st.strBytes, st.keyHash, st.strHash, st.numBits)
	case "typed-canada":
		if err := runTypedCanada(data, iters); err != nil {
			fmt.Fprintln(os.Stderr, "json error:", err)
			os.Exit(1)
		}
	case "typed-citm":
		if err := runTypedCitm(data, iters); err != nil {
			fmt.Fprintln(os.Stderr, "json error:", err)
			os.Exit(1)
		}
	case "typed-twitter":
		if err := runTypedTwitter(data, iters); err != nil {
			fmt.Fprintln(os.Stderr, "json error:", err)
			os.Exit(1)
		}
	default:
		fmt.Fprintln(os.Stderr, "unknown mode:", mode)
		os.Exit(2)
	}
}